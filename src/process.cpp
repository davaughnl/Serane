// The process tool: commands that keep running after bash returns, with their output and logs.
#include "process_internal.hpp"

namespace ax {

namespace process_detail {

std::mutex g_all_mu;
std::set<Processes*>& all_processes() {
  static auto* all = new std::set<Processes*>;  // never destroyed: the signal thread may still use it
  return *all;
}

}  // namespace process_detail

void Processes::read_output(std::shared_ptr<Proc> p) {
  block_sigint();
  std::string buf(65536, '\0'), text;
  const int fd = p->fd, exit_fd = open_exit_fd(p->pid);
  bool eof = false, exited = false;
  int backoff_ms = 1;  // only used without an exit fd
  while (!eof || !exited) {
    pollfd fds[3] = {{eof ? -1 : fd, POLLIN, 0}, {exited ? -1 : exit_fd, POLLIN, 0}, {p->wake[0], POLLIN, 0}};
    const bool timed = !exited && exit_fd < 0;
    poll(fds, 3, timed ? backoff_ms : -1);
    if (timed) backoff_ms = std::min(backoff_ms * 2, 50);
    if (fds[2].revents) break;

    // Check for the exit before reading: all it wrote is then ready to read.
    int code = 0;
    const bool now_exited = !exited && (timed || fds[1].revents) && has_exited(p->pid, fds[1].revents & POLLIN, code);
    for (size_t got = 0; !eof && got < (1 << 20);) {
      const ssize_t n = read(fd, buf.data(), buf.size());
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
      if (n <= 0) {  // a terminal reports its end as EIO on Linux
        eof = true;
        break;
      }
      got += static_cast<size_t>(n);
      const std::string_view data(buf.data(), static_cast<size_t>(n));
      std::lock_guard<std::mutex> g(p->mu);
      p->total += data.size();
      p->last_output = Clock::now();
      // Escape sequences and progress redraws (\r) are noise to the model, in a
      // terminal or not: keep the text and the final state of each line.
      text.clear();
      p->cleaner.feed(data, text);
      p->add(text);
      if (p->live && !text.empty()) p->live(text);
      if (p->listener && p->listener->output && !text.empty()) p->listener->output(p->id, text);
    }
    if (now_exited) {
      exited = true;
      {
        std::lock_guard<std::mutex> g(p->mu);
        p->exited = true;
        p->code = code;
        p->cv.notify_all();
      }
      if (p->listener && p->listener->exited) p->listener->exited(p->id, code, p->command);
    }
  }
  if (exit_fd >= 0) close(exit_fd);
  std::lock_guard<std::mutex> g(p->mu);
  close(p->fd);
  p->fd = -1;
  // Under the lock: nothing may signal this pid once it is free for reuse.
  while (waitpid(p->pid, nullptr, exited ? 0 : WNOHANG) < 0 && errno == EINTR) {}
  p->ended = true;
  if (p->watched) p->write_end();
  p->cv.notify_all();
}

Processes::Processes() : logs_(std::make_shared<Logs>()) {
  std::lock_guard<std::mutex> g(g_all_mu);
  all_processes().insert(this);
}

Processes::~Processes() {
  {
    std::lock_guard<std::mutex> g(g_all_mu);
    all_processes().erase(this);
  }
  stop_all();
}

std::string Processes::log_dir() const { return logs_->peek(); }

std::string Processes::keep(const std::string& text, bool counted) {
  std::lock_guard<std::mutex> g(mu_);
  const std::string dir = logs_->get();
  if (dir.empty()) return "";
  const std::string path = dir + "/result-" + std::to_string(next_kept_++) + ".txt";
  const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return "";
  bool ok = true;
  const size_t size = std::min(text.size(), kMaxKept);
  for (size_t done = 0; ok && done < size;) {
    const ssize_t n = write(fd, text.data() + done, size - done);
    if (n > 0) done += static_cast<size_t>(n);
    else if (n == 0 || errno != EINTR) ok = false;
  }
  ok = close(fd) == 0 && ok;
  if (!ok || size < text.size()) {  // don't say that it has everything
    unlink(path.c_str());
    return "";
  }
  if (!counted) return path;  // small, and gone when pikachu exits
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

bool Processes::running(int id) const {
  auto p = find(id);
  if (!p) return false;
  std::lock_guard<std::mutex> g(p->mu);
  return !p->exited;
}

bool Processes::told_exit(int id) const {
  auto p = find(id);
  if (!p) return true;  // retired: it was reported before it went
  std::lock_guard<std::mutex> g(p->mu);
  return p->told_exit;
}

std::shared_ptr<Processes::Proc> Processes::find(int id) const {
  std::lock_guard<std::mutex> g(mu_);
  for (const auto& p : procs_)
    if (p->id == id && p->background) return p;
  return nullptr;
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
    if (p->ended && !p->watched && !log.empty()) p->write_end();
    p->watched = true;
    out.push_back({p->id, !p->ended, short_command(p->command), p->status(), log});
  }
  std::sort(out.begin(), out.end(), [](const View& a, const View& b) { return a.id < b.id; });
  return out;
}

void Processes::retire(const std::shared_ptr<Proc>& p) {
  if (p->reader.joinable()) p->reader.join();
  std::string summary;
  {
    std::lock_guard<std::mutex> g(p->mu);
    if (p->background)
      summary = "process " + std::to_string(p->id) + " (" + short_command(p->command) + "): " + p->status() + p->log_note();
    if (p->log_fd >= 0) close(p->log_fd);
    p->log_fd = -1;
    p->log_failed = true;  // nothing more is written
    p->fresh = Window{};
    std::string().swap(p->recent);
  }
  std::lock_guard<std::mutex> g(mu_);
  procs_.erase(std::remove(procs_.begin(), procs_.end(), p), procs_.end());
  if (summary.empty() && !p->log_started) return;
  ended_.push_back({p->id, std::move(summary), p});
  if (ended_.size() > kMaxEnded) {
    for (const char* suffix : {".log", "-recent.log", ".log.end"})
      if (const std::string path = ended_.front().proc->log_path(suffix); !path.empty()) unlink(path.c_str());
    ended_.pop_front();
  }
}

std::string Processes::verification(Proc& p, bool* recognized) {
  if (!p.checks || !p.ended || !p.exited || p.stopped) return "";
  auto checks = std::move(p.checks);
  checks->finish();
  if (recognized) *recognized = checks->has_diagnostics();
  std::lock_guard<std::mutex> g(verification_mu_);
  std::string note = verification_history_.report(p.command, p.code, *checks);
  if (!note.empty()) {
    if (verification_events_.size() == 32) verification_events_.erase(verification_events_.begin());
    verification_events_.push_back({p.command, note, p.code, checks->has_findings(), checks->no_tests()});
  }
  return note;
}

std::vector<VerificationEvent> Processes::take_verification() {
  std::lock_guard<std::mutex> g(verification_mu_);
  std::vector<VerificationEvent> events;
  events.swap(verification_events_);
  return events;
}

ToolResult Processes::run(const Value& in, const ToolContext& ctx) {
  ToolResult e;
  const Value* cmd = in.find("command");
  if (!cmd || !cmd->is_string()) return err("parameter 'command' must be a string");
  long wait_ms = 0;
  bool tty = false;
  if (!get_flag(in, "tty", tty, e) || !get_wait(in, tty ? kTerminalWaitMs : kBashWaitMs, wait_ms, e)) return e;
  if (const Value* preview = in.find("preview"); preview && !preview->is_bool())
    return err("parameter 'preview' must be a boolean");

  auto p = std::make_shared<Proc>();
  p->command = cmd->as_str();
  p->tty = tty;
  p->cleaner.keep_crlf(!tty);
  p->preview = ctx.tool_previews && !tty && in["preview"].as_bool(true);
  p->logs = logs_;
  p->live = ctx.on_output;
  if ((ctx.verification || p->preview) && !tty && !is_read_only_command(p->command))
    p->checks = std::make_unique<VerificationOutput>();

  SpawnSpec spec;
  spec.argv = {access("/bin/bash", X_OK) == 0 ? "/bin/bash" : "/bin/sh", "-c", p->command};
  spec.cwd = ctx.cwd;
  spec.new_session = true;
  if (tty) spec.env = {{"TERM", "dumb"}, {"PAGER", "cat"}, {"GIT_PAGER", "cat"}};
  else if (is_read_only_command(p->command)) spec.env = git_safe_env();
  std::unique_ptr<CallServer> calls;
  if (ctx.on_call && !is_read_only_command(p->command)) {
    if (!tty)
      calls = CallServer::start(logs_->get(), [p] {
        std::lock_guard<std::mutex> g(p->mu);
        p->cv.notify_all();
      });
    // Without a server, `pikachu mcp call` says why it can't work.
    spec.env.emplace_back("PIKACHU_BIN", own_path());
    if (!tty) spec.env.emplace_back("PIKACHU_CALLS", calls ? calls->address() : kNoCalls);
  }
  {
    std::lock_guard<std::mutex> g(mu_);
    if (closing_) return err("pikachu is exiting");
    if (procs_.size() >= kMaxRunning) {
      std::string ids;
      for (const auto& q : procs_) ids += (ids.empty() ? "" : ", ") + std::to_string(q->id);
      return err("Not run: " + std::to_string(kMaxRunning) + " processes are already running (" + ids +
                 "). Stop one with the process tool first.");
    }
    int theirs = -1, devnull = -1;
    if (!make_pipe(p->wake)) return err(std::string("pipe: ") + std::strerror(errno));
    if (tty) {
      if (!open_terminal(p->fd, theirs, spec.tty)) {
        p->fd = -1;
        return err(std::string("couldn't open a terminal: ") + std::strerror(errno));
      }
      spec.stdin_fd = theirs;
    } else {
      int out[2];
      if (!make_pipe(out)) return err(std::string("pipe: ") + std::strerror(errno));
      p->fd = out[0];
      theirs = out[1];
      devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
      spec.stdin_fd = devnull;
    }
    spec.stdout_fd = spec.stderr_fd = theirs;
    std::string error;
    p->pid = spawn_child(spec, error);
    close(theirs);
    if (devnull >= 0) close(devnull);
    if (p->pid < 0) return err(error.empty() ? "spawn failed" : error);
    fcntl(p->fd, F_SETFL, fcntl(p->fd, F_GETFL) | O_NONBLOCK);
    p->id = next_id_++;
    p->listener = listener_;
    p->last_output = Clock::now();
    try {
      p->reader = std::thread(read_output, p);
    } catch (const std::system_error&) {
      kill_session(p->pid, SIGKILL);
      while (waitpid(p->pid, nullptr, 0) < 0 && errno == EINTR) {}
      return err("couldn't start a thread to read the command's output");
    }
    procs_.push_back(p);
  }

  if (!p->wait(milliseconds(wait_ms), ctx.cancel, [&] {
        return p->exited || (tty && p->quiet(0)) || (ctx.stop_waiting && ctx.stop_waiting->load());
      }, calls.get(), ctx.on_call)) {
    stop_procs({p}, 0);
    calls.reset();  // after that, or the command could go on when its call fails
    std::string text;
    {
      std::lock_guard<std::mutex> g(p->mu);
      p->live = {};
      text = p->take();
    }
    retire(p);
    return err(text + "\n[command interrupted by user]");
  }

  const bool called = calls && (calls->used() || p->command.find("mcp call") != std::string::npos);
  calls.reset();  // before taking mu, which its thread may be waiting for
  std::unique_lock<std::mutex> lk(p->mu);
  p->live = {};
  ToolResult res;
  res.is_error = p->exited && p->code != 0;
  if (!p->ended) {
    p->start_log();
    p->background = true;
    p->told_exit = p->exited;
    res.text = p->take();
    if (res.text.empty()) res.text = "(no output yet)";
    res.text += "\n[process " + std::to_string(p->id) + ": " + p->status() + p->log_note() + "]";
    res.process = p->id;
    if (!p->exited && ctx.stop_waiting && ctx.stop_waiting->load())
      res.text += "\n[the user sent a message, so pikachu stopped waiting]";
    if (!p->exited && called) res.text += "\n[it can't call MCP tools any more]";
    return res;
  }
  bool recognized = false;
  res.verification = verification(*p, &recognized);
  res.text = p->take(recognized ? std::string_view(res.verification) : std::string_view());
  if (res.text.empty()) res.text = "(no output)";
  if (const std::string note = p->log_note(); !note.empty()) res.text += "\n[" + note.substr(2) + "]";
  if (p->code != 0) res.text += "\n[exit code: " + std::to_string(p->code) + "]";
  res.exit_code = p->code;
  lk.unlock();
  retire(p);
  return res;
}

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
  if (!p) {
    {
      std::lock_guard<std::mutex> g(mu_);
      for (const auto& old : ended_)
        if (old.id == id && !old.summary.empty()) return typing || stop ? old.summary : "";
    }
    std::string ids;
    for (const auto& s : list()) ids += "\n" + s;
    return "There is no process " + std::to_string(id) + "." + (ids.empty() ? " None are running." : " Running:" + ids);
  }
  if (typing && !p->tty)
    return "Process " + std::to_string(id) + " has no terminal, so it can't take input. Start the command again with tty=true.";
  return "";
}

std::string Processes::about(const Value& in) const {
  const auto p = find(get_id(in));
  if (!p) return "";
  std::lock_guard<std::mutex> g(p->mu);
  // A prompt is usually an unfinished line, which the cleaner still holds.
  const std::string& line = p->cleaner.line().empty() ? p->last_line : p->cleaner.line();
  return "process " + std::to_string(p->id) + ": " + p->command +
         (line.empty() ? "" : "\nlast line: " + line.substr(line.size() > 200 ? line.size() - 200 : 0));
}

std::string Processes::news() {
  std::vector<std::shared_ptr<Proc>> procs;
  std::string out;
  bool announce = false;
  {
    std::lock_guard<std::mutex> g(mu_);
    procs = procs_;
    std::swap(announce, announce_);
    if (announce)
      for (const auto& old : ended_)
        if (!old.summary.empty()) out += "\n" + old.summary;
  }
  for (const auto& p : procs) {
    std::unique_lock<std::mutex> lk(p->mu);
    if (!p->background) continue;
    const bool changed = p->ended || (p->exited && !p->told_exit);
    if (!changed && !announce) continue;
    out += "\nprocess " + std::to_string(p->id) + " (" + short_command(p->command) + "): " + p->status() + p->log_note();
    if (changed && p->code != 0 && !p->stopped) {  // save a call to find out why
      std::string text = p->take();
      if (text.size() > 1000) {
        size_t cut = text.size() - 1000;
        while (cut < text.size() && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) ++cut;
        text = "…" + text.substr(cut);
      }
      if (!text.empty()) out += "\nThe end of its output:\n" + text;
    }
    if (std::string note = verification(*p); !note.empty()) out += "\n" + note;
    p->told_exit = p->exited;
    const bool ended = p->ended;
    lk.unlock();
    if (ended) retire(p);
  }
  return out.empty() ? "" : "[pikachu] Processes:" + out;
}

void Processes::forget() {
  std::lock_guard<std::mutex> g(mu_);
  announce_ = true;
}

std::vector<std::string> Processes::list() const {
  std::vector<std::shared_ptr<Proc>> procs;
  {
    std::lock_guard<std::mutex> g(mu_);
    procs = procs_;
  }
  std::vector<std::string> out;
  for (const auto& p : procs) {
    std::lock_guard<std::mutex> g(p->mu);
    if (!p->background || p->ended) continue;
    const auto s = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - p->started).count();
    out.push_back("process " + std::to_string(p->id) + " (" + short_command(p->command) + "): " + p->status() + ", started " +
                  (s < 60 ? std::to_string(s) + "s" : std::to_string(s / 60) + "m") + " ago");
  }
  return out;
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
