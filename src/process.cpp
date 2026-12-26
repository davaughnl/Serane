// Running commands and reporting on them.
#include "login_env.hpp"
#include "process_internal.hpp"

namespace ax {

namespace process_detail {

std::mutex g_all_mu;
std::set<Processes*>& all_processes() {
  static auto* all = new std::set<Processes*>;  // never destroyed, as the signal thread may still use it
  return *all;
}

}  // namespace process_detail

namespace {

constexpr size_t kMaxVerificationEvents = 32;
constexpr size_t kPreviewLine = 200;  // of the last line, shown for an approval
constexpr size_t kNewsTail = 1000;    // of a failed process's output

// The last `max` bytes of `text`, starting on a whole character, marked if anything was cut.
std::string output_tail(const std::string& text, size_t max) {
  if (text.size() <= max) return text;
  size_t cut = text.size() - max;
  while (cut < text.size() && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) ++cut;
  return "…" + text.substr(cut);
}

std::string age(Clock::time_point since) {
  const auto s = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - since).count();
  return s < 60 ? std::to_string(s) + "s" : std::to_string(s / 60) + "m";
}

}  // namespace

// ---- reading a command's output ----

// The life of one command's reader thread.
struct Processes::Reader {
  static constexpr size_t kChunk = 65536;
  static constexpr size_t kPerRound = 1 << 20;  // read at most about this much before checking the rest

  Proc& p;
  const int fd, exit_fd;
  std::string buf, text;
  bool eof = false, exited = false;
  int backoff_ms = 1;  // used without an exit fd

  explicit Reader(Proc& proc) : p(proc), fd(proc.fd), exit_fd(open_exit_fd(proc.pid)), buf(kChunk, '\0') {}
  ~Reader() {
    if (exit_fd >= 0) close(exit_fd);
  }

  void run() {
    while (!eof || !exited)
      if (!step()) break;
  }

  // Waits for output or the exit and handles it. False once told to give up.
  bool step() {
    pollfd fds[3] = {{eof ? -1 : fd, POLLIN, 0}, {exited ? -1 : exit_fd, POLLIN, 0}, {p.wake[0], POLLIN, 0}};
    const bool timed = !exited && exit_fd < 0;
    poll(fds, 3, timed ? backoff_ms : -1);
    if (timed) backoff_ms = std::min(backoff_ms * 2, 50);
    if (fds[2].revents) return false;

    // Check for the exit before reading, so that all it wrote is ready to read.
    int code = 0;
    const bool now_exited = !exited && (timed || fds[1].revents) && has_exited(p.pid, fds[1].revents & POLLIN, code);
    drain();
    if (now_exited) note_exit(code);
    return true;
  }

  // Reads what is ready now.
  void drain() {
    for (size_t got = 0; !eof && got < kPerRound;) {
      const ssize_t n = read(fd, buf.data(), buf.size());
      if (n > 0) {
        got += static_cast<size_t>(n);
        deliver(std::string_view(buf.data(), static_cast<size_t>(n)));
      } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return;
      } else if (n == 0 || errno != EINTR) {
        eof = true;  // a terminal reports its end as EIO on Linux
      }
    }
  }

  void deliver(std::string_view data) {
    std::lock_guard<std::mutex> g(p.mu);
    p.total += data.size();
    p.last_output = Clock::now();
    text.clear();
    p.cleaner.feed(data, text);
    p.add(text);
    if (text.empty()) return;
    if (p.live) p.live(text);
    if (p.listener && p.listener->output) p.listener->output(p.id, text);
  }

  void note_exit(int code) {
    exited = true;
    {
      std::lock_guard<std::mutex> g(p.mu);
      p.exited = true;
      p.code = code;
      p.cv.notify_all();
    }
    if (p.listener && p.listener->exited) p.listener->exited(p.id, code, p.command);
  }

  // Closes the output and reaps the command, if it has exited.
  void finish() {
    std::lock_guard<std::mutex> g(p.mu);
    close(p.fd);
    p.fd = -1;
    // Under the lock: nothing may signal this pid once it is free for reuse.
    while (waitpid(p.pid, nullptr, exited ? 0 : WNOHANG) < 0 && errno == EINTR) {}
    p.ended = true;
    if (p.watched) p.write_end();
    p.cv.notify_all();
  }
};

void Processes::read_output(std::shared_ptr<Proc> p) {
  block_sigint();
  Reader reader(*p);
  reader.run();
  reader.finish();
}

// ---- starting a command ----

// One call of the bash tool, from its parameters to its result.
struct Processes::Launch {
  Processes& owner;
  const ToolContext& ctx;
  std::shared_ptr<Proc> p = std::make_shared<Proc>();
  SpawnSpec spec;
  std::unique_ptr<CallServer> calls;  // for the MCP calls the command makes
  long wait_ms = 0;
  bool read_only = false;

  // False, with the error in `e`, if the parameters are wrong.
  bool parse(const Value& in, ToolResult& e) {
    const auto reject = [&](const char* why) {
      e = err(why);
      return false;
    };
    const Value* cmd = in.find("command");
    if (!cmd || !cmd->is_string()) return reject("parameter 'command' must be a string");
    bool tty = false;
    if (!get_flag(in, "tty", tty, e) || !get_wait(in, tty ? kTerminalWaitMs : kBashWaitMs, wait_ms, e)) return false;
    if (const Value* preview = in.find("preview"); preview && !preview->is_bool())
      return reject("parameter 'preview' must be a boolean");

    p->command = cmd->as_str();
    p->tty = tty;
    p->cleaner.keep_crlf(!tty);
    p->preview = ctx.tool_previews && !tty && in["preview"].as_bool(true);
    p->logs = owner.logs_;
    p->live = ctx.on_output;
    read_only = is_read_only_command(p->command);
    if ((ctx.verification || p->preview) && !tty && !read_only) p->checks = std::make_unique<VerificationOutput>();
    return true;
  }

  void prepare() {
    spec.argv = {access("/bin/bash", X_OK) == 0 ? "/bin/bash" : "/bin/sh", "-c", p->command};
    spec.cwd = ctx.cwd;
    spec.new_session = true;
    if (p->tty) spec.env = {{"TERM", "dumb"}, {"PAGER", "cat"}, {"GIT_PAGER", "cat"}};
    else if (read_only) spec.env = git_safe_env();
    if (ctx.on_call && !read_only) offer_calls();
    add_login_env();
  }

  // What this process lacks of the login shell's environment. What is set above wins.
  void add_login_env() {
    for (auto& entry : command_login_env(ctx.cancel)) {
      const bool set = std::any_of(spec.env.begin(), spec.env.end(), [&](const auto& e) { return e.first == entry.first; });
      if (!set) spec.env.push_back(std::move(entry));
    }
  }

  void offer_calls() {
    if (!p->tty)
      calls = CallServer::start(owner.logs_->get(), [proc = p] {
        std::lock_guard<std::mutex> g(proc->mu);
        proc->cv.notify_all();
      });
    // Without a server, `serane mcp call` says why it can't work.
    spec.env.emplace_back("SERANE_BIN", own_path());
    if (!p->tty) spec.env.emplace_back("SERANE_CALLS", calls ? calls->address() : kNoCalls);
  }

  // Why no more can be started, or "". Call with owner.mu_ held.
  std::string no_room() const {
    if (owner.closing_) return "serane is exiting";
    if (owner.procs_.size() < kMaxRunning) return "";
    std::string ids;
    for (const auto& q : owner.procs_) ids += (ids.empty() ? "" : ", ") + std::to_string(q->id);
    return "Not run: " + std::to_string(kMaxRunning) + " processes are already running (" + ids +
           "). Stop one with the process tool first.";
  }

  // Makes our end of the command's output, in p->fd, and its end, in `theirs`. Returns what failed, or "".
  std::string open_output(int& theirs, int& devnull) {
    const auto failed = [](const char* what) { return what + std::string(std::strerror(errno)); };
    if (!make_pipe(p->wake)) return failed("pipe: ");
    if (p->tty) {
      if (!open_terminal(p->fd, theirs, spec.tty)) {
        p->fd = -1;
        return failed("couldn't open a terminal: ");
      }
      spec.stdin_fd = theirs;
    } else {
      int out[2];
      if (!make_pipe(out)) return failed("pipe: ");
      p->fd = out[0];
      theirs = out[1];
      devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
      spec.stdin_fd = devnull;
    }
    spec.stdout_fd = spec.stderr_fd = theirs;
    return "";
  }

  std::string spawn() {
    int theirs = -1, devnull = -1;
    if (std::string error = open_output(theirs, devnull); !error.empty()) return error;
    std::string error;
    p->pid = spawn_child(spec, error);
    close(theirs);
    if (devnull >= 0) close(devnull);
    if (p->pid >= 0) return "";
    return error.empty() ? "spawn failed" : error;
  }

  // Spawns the command and its reader, and lists it. Returns why it couldn't, or "".
  std::string start() {
    std::lock_guard<std::mutex> g(owner.mu_);
    if (std::string error = no_room(); !error.empty()) return error;
    if (std::string error = spawn(); !error.empty()) return error;
    fcntl(p->fd, F_SETFL, fcntl(p->fd, F_GETFL) | O_NONBLOCK);
    p->id = owner.next_id_++;
    p->listener = owner.listener_;
    p->last_output = Clock::now();
    try {
      p->reader = std::thread(read_output, p);
    } catch (const std::system_error&) {
      kill_session(p->pid, SIGKILL);
      while (waitpid(p->pid, nullptr, 0) < 0 && errno == EINTR) {}
      return "couldn't start a thread to read the command's output";
    }
    owner.procs_.push_back(p);
    return "";
  }

  bool stop_waiting() const { return ctx.stop_waiting && ctx.stop_waiting->load(); }

  // False if the user interrupted.
  bool wait() {
    const auto done = [&] { return p->exited || (p->tty && p->quiet(0)) || stop_waiting(); };
    return p->wait(milliseconds(wait_ms), ctx.cancel, done, calls.get(), ctx.on_call);
  }

  ToolResult interrupted() {
    stop_procs({p}, 0);
    calls.reset();  // after that, or the command could go on when its call fails
    std::string text;
    {
      std::lock_guard<std::mutex> g(p->mu);
      p->live = {};
      text = p->take();
    }
    owner.retire(p);
    return err(text + "\n[command interrupted by user]");
  }

  // The command goes on as a numbered process. Call with p->mu held.
  ToolResult background(bool called) {
    p->start_log();
    p->background = true;
    p->told_exit = p->exited;
    ToolResult res;
    res.is_error = p->exited && p->code != 0;
    res.text = p->take();
    if (res.text.empty()) res.text = "(no output yet)";
    res.text += "\n[process " + std::to_string(p->id) + ": " + p->status() + p->log_note() + "]";
    res.process = p->id;
    if (p->exited) return res;
    if (stop_waiting()) res.text += "\n[the user sent a message, so serane stopped waiting]";
    if (called) res.text += "\n[it can't call MCP tools any more]";
    return res;
  }

  // The result of a command that is over. Call with p->mu held.
  ToolResult completed() {
    ToolResult res;
    res.is_error = p->exited && p->code != 0;
    bool recognized = false;
    res.verification = owner.verification(*p, &recognized);
    res.text = p->take(recognized ? std::string_view(res.verification) : std::string_view());
    if (res.text.empty()) res.text = "(no output)";
    if (const std::string note = p->log_note(); !note.empty()) res.text += "\n[" + note.substr(2) + "]";
    if (p->code != 0) res.text += "\n[exit code: " + std::to_string(p->code) + "]";
    res.exit_code = p->code;
    return res;
  }

  ToolResult result() {
    const bool called = calls && (calls->used() || p->command.find("mcp call") != std::string::npos);
    calls.reset();  // before taking mu, which its thread may be waiting for
    std::unique_lock<std::mutex> lk(p->mu);
    p->live = {};
    if (!p->ended) return background(called);
    ToolResult res = completed();
    lk.unlock();
    owner.retire(p);
    return res;
  }
};

ToolResult Processes::run(const Value& in, const ToolContext& ctx) {
  Launch launch{*this, ctx};
  ToolResult e;
  if (!launch.parse(in, e)) return e;
  launch.prepare();
  if (const std::string error = launch.start(); !error.empty()) return err(error);
  return launch.wait() ? launch.result() : launch.interrupted();
}

// ---- the list of processes ----

namespace {

void enroll(Processes* processes, bool in) {
  std::lock_guard<std::mutex> g(g_all_mu);
  if (in) all_processes().insert(processes);
  else all_processes().erase(processes);
}

}  // namespace

Processes::Processes() : logs_(std::make_shared<Logs>()) { enroll(this, true); }

Processes::~Processes() {
  enroll(this, false);
  stop_all();
}

std::shared_ptr<Processes::Proc> Processes::find(int id) const {
  std::lock_guard<std::mutex> g(mu_);
  const auto it = std::find_if(procs_.begin(), procs_.end(), [id](const auto& p) { return p->id == id && p->background; });
  return it == procs_.end() ? nullptr : *it;
}

std::vector<std::shared_ptr<Processes::Proc>> Processes::snapshot() const {
  std::lock_guard<std::mutex> g(mu_);
  return procs_;
}

bool Processes::running(int id) const {
  const auto p = find(id);
  if (!p) return false;
  std::lock_guard<std::mutex> g(p->mu);
  return !p->exited;
}

bool Processes::told_exit(int id) const {
  const auto p = find(id);
  if (!p) return true;  // retired: it was reported before it went
  std::lock_guard<std::mutex> g(p->mu);
  return p->told_exit;
}

std::vector<std::string> Processes::list() const {
  std::vector<std::string> out;
  for (const auto& p : snapshot()) {
    std::lock_guard<std::mutex> g(p->mu);
    if (p->background && !p->ended)
      out.push_back(p->label() + ": " + p->status() + ", started " + age(p->started) + " ago");
  }
  return out;
}

std::vector<Processes::View> Processes::views() {
  std::vector<std::shared_ptr<Proc>> found;
  {
    std::lock_guard<std::mutex> g(mu_);
    for (const Ended& e : ended_) found.push_back(e.proc);
    found.insert(found.end(), procs_.begin(), procs_.end());
  }
  std::vector<View> out;
  for (const auto& p : found) {
    std::lock_guard<std::mutex> g(p->mu);
    if (!p->background) continue;
    std::string log = p->log_path(".log");
    if (!log.empty() && access(log.c_str(), R_OK) != 0) log.clear();
    // The first time someone is told of the log of one that has already ended.
    if (p->ended && !p->watched && !log.empty()) p->write_end();
    p->watched = true;
    out.push_back({p->id, !p->ended, short_command(p->command), p->status(), log});
  }
  std::sort(out.begin(), out.end(), [](const View& a, const View& b) { return a.id < b.id; });
  return out;
}

// ---- after a process ends ----

void Processes::retire(const std::shared_ptr<Proc>& p) {
  if (p->reader.joinable()) p->reader.join();
  std::string summary;
  {
    std::lock_guard<std::mutex> g(p->mu);
    if (p->background) summary = p->label() + ": " + p->status() + p->log_note();
    // Its log stays; what was only needed while it ran goes.
    if (p->log_fd >= 0) close(p->log_fd);
    p->log_fd = -1;
    p->log_failed = true;  // nothing more is written
    p->fresh = Window{};
    std::string().swap(p->recent);
  }
  std::lock_guard<std::mutex> g(mu_);
  procs_.erase(std::remove(procs_.begin(), procs_.end(), p), procs_.end());
  if (!summary.empty() || p->log_started) remember({p->id, std::move(summary), p});
}

// Keeps the last ones that ended, and deletes the logs of older ones. Call with mu_ held.
void Processes::remember(Ended ended) {
  ended_.push_back(std::move(ended));
  if (ended_.size() <= kMaxEnded) return;
  const Proc& oldest = *ended_.front().proc;
  for (const char* suffix : {".log", "-recent.log", ".log.end"})
    if (const std::string path = oldest.log_path(suffix); !path.empty()) unlink(path.c_str());
  ended_.pop_front();
}

std::string Processes::verification(Proc& p, bool* recognized) {
  if (!p.checks || !p.ended || !p.exited || p.stopped) return "";
  const auto checks = std::move(p.checks);
  checks->finish();
  if (recognized) *recognized = checks->has_diagnostics();
  std::lock_guard<std::mutex> g(verification_mu_);
  std::string note = verification_history_.report(p.command, p.code, *checks);
  if (note.empty()) return note;
  if (verification_events_.size() == kMaxVerificationEvents) verification_events_.erase(verification_events_.begin());
  verification_events_.push_back({p.command, note, p.code, checks->has_findings(), checks->no_tests()});
  return note;
}

std::vector<VerificationEvent> Processes::take_verification() {
  std::lock_guard<std::mutex> g(verification_mu_);
  return std::exchange(verification_events_, {});
}

// ---- what the user and the model are told ----

std::string Processes::refuse(const Value& in) const {
  const int id = get_id(in);
  if (!id) return "parameter 'id' must be a process number";
  ToolResult e;
  bool stop = false;
  long wait_ms = 0;
  if (!get_flag(in, "stop", stop, e) || !get_wait(in, 0, wait_ms, e)) return e.text;
  const Value* input = in.find("input");
  if (input && !input->is_null() && !input->is_string()) return "parameter 'input' must be a string";
  const bool typing = input && !input->as_str().empty();
  if (typing && stop) return "use either 'input' or 'stop', not both";

  const auto p = find(id);
  if (!p) return gone(id, typing || stop);
  if (typing && !p->tty)
    return "Process " + std::to_string(id) + " has no terminal, so it can't take input. Start the command again with tty=true.";
  return "";
}

// Why a call about a process that isn't running can't work. Checking on one that ended is fine; acting on it isn't.
std::string Processes::gone(int id, bool acting) const {
  {
    std::lock_guard<std::mutex> g(mu_);
    for (const auto& old : ended_)
      if (old.id == id && !old.summary.empty()) return acting ? old.summary : "";
  }
  std::string ids;
  for (const auto& s : list()) ids += "\n" + s;
  return "There is no process " + std::to_string(id) + "." + (ids.empty() ? " None are running." : " Running:" + ids);
}

std::string Processes::about(const Value& in) const {
  const auto p = find(get_id(in));
  if (!p) return "";
  std::lock_guard<std::mutex> g(p->mu);
  // A prompt is usually an unfinished line, which the cleaner still holds.
  std::string line = p->cleaner.line().empty() ? p->last_line : p->cleaner.line();
  if (line.size() > kPreviewLine) line.erase(0, line.size() - kPreviewLine);
  std::string out = "process " + std::to_string(p->id) + ": " + p->command;
  if (!line.empty()) out += "\nlast line: " + line;
  return out;
}

// What news() says about a process, if anything, retiring it if it has ended.
std::string Processes::update(const std::shared_ptr<Proc>& p, bool announce) {
  std::unique_lock<std::mutex> lk(p->mu);
  if (!p->background) return "";
  const bool changed = p->ended || (p->exited && !p->told_exit);
  if (!changed && !announce) return "";
  std::string out = "\n" + p->label() + ": " + p->status() + p->log_note();
  if (changed && p->code != 0 && !p->stopped) {  // save a call to find out why
    const std::string text = output_tail(p->take(), kNewsTail);
    if (!text.empty()) out += "\nThe end of its output:\n" + text;
  }
  if (const std::string note = verification(*p); !note.empty()) out += "\n" + note;
  p->told_exit = p->exited;
  const bool ended = p->ended;
  lk.unlock();
  if (ended) retire(p);
  return out;
}

std::string Processes::news() {
  std::vector<std::shared_ptr<Proc>> procs;
  std::string out;
  bool announce = false;
  {
    std::lock_guard<std::mutex> g(mu_);
    procs = procs_;
    announce = std::exchange(announce_, false);
    if (announce)
      for (const auto& old : ended_)
        if (!old.summary.empty()) out += "\n" + old.summary;
  }
  for (const auto& p : procs) out += update(p, announce);
  return out.empty() ? "" : "[serane] Processes:" + out;
}

void Processes::forget() {
  std::lock_guard<std::mutex> g(mu_);
  announce_ = true;
}

// ---- the rest ----

std::string Processes::log_dir() const { return logs_->peek(); }

std::string Processes::keep(const std::string& text, bool counted) {
  std::lock_guard<std::mutex> g(mu_);
  const std::string dir = logs_->get();
  if (dir.empty()) return "";
  const std::string path = dir + "/result-" + std::to_string(next_kept_++) + ".txt";
  const int fd = create_file(path, O_EXCL);
  if (fd < 0) return "";
  const bool written = write_fd(fd, std::string_view(text).substr(0, kMaxKept));
  if (close(fd) != 0 || !written || text.size() > kMaxKept) {  // don't say that it has everything
    unlink(path.c_str());
    return "";
  }
  if (!counted) return path;  // small, and gone when serane exits
  kept_.push_back(path);
  if (kept_.size() > kMaxKeptFiles) {
    unlink(kept_.front().c_str());
    kept_.pop_front();
  }
  return path;
}

void Processes::set_listener(Listener listener) {
  std::lock_guard<std::mutex> g(mu_);
  listener_ = std::make_shared<const Listener>(std::move(listener));
}

int Processes::last_id() const {
  std::lock_guard<std::mutex> g(mu_);
  return next_id_ - 1;
}

void Processes::number_after(int id) {
  std::lock_guard<std::mutex> g(mu_);
  next_id_ = std::max(next_id_, id + 1);
}

}  // namespace ax
