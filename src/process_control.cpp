// Typing into processes, and stopping them.
#include "process_internal.hpp"

#include <csignal>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ax {

namespace {

// One process being stopped, with every member its session has been seen to have. These are templates because
// Processes::Proc is private.
template <class Proc>
struct Stopping {
  std::shared_ptr<Proc> proc;
  std::set<pid_t> members = {};

  // Signals the whole session, unless the process is over or has nothing left to signal.
  void signal(int sig) {
    Proc& p = *proc;
    std::lock_guard<std::mutex> g(p.mu);
    if (p.ended) return;
    p.stopped = true;
    bool any = !p.exited;
    for (pid_t pid : session_members(p.pid)) {
      members.insert(pid);
      any = any || pid != p.pid;
    }
    if (!any) {  // whatever has its output open left the session
      p.give_up();
      return;
    }
    kill_session(p.pid, sig);
    if (sig != SIGTERM) return;
    if (p.tty) kill_session(p.pid, SIGHUP);  // interactive shells ignore SIGTERM
    kill_session(p.pid, SIGCONT);            // a suspended process can't act on it
  }

  bool ended_by(Clock::time_point when) const {
    std::unique_lock<std::mutex> lk(proc->mu);
    return proc->cv.wait_until(lk, when, [&] { return proc->ended; });
  }

  // Something outside its session still has the output open. Stop reading it.
  void abandon_output() const {
    std::unique_lock<std::mutex> lk(proc->mu);
    if (proc->ended) return;
    proc->give_up();
    proc->cv.wait_for(lk, milliseconds(1000), [&] { return proc->ended; });
  }

  // Jobs that weren't holding the output may still be shutting down. While one of them is alive its session
  // id can't be reused, so a match is still ours.
  void kill_stragglers(Clock::time_point deadline) {
    const pid_t session = proc->pid;
    auto left = [&] {
      std::erase_if(members, [&](pid_t pid) { return pid == session || getsid(pid) != session; });
      return !members.empty();
    };
    while (left() && Clock::now() < deadline) std::this_thread::sleep_for(milliseconds(10));
    for (pid_t pid : members)
      if (getsid(pid) == session) kill(pid, SIGKILL);
  }
};

// Signals them all, then waits up to ms. True if every one has ended.
template <class Proc>
bool signal_and_wait(std::vector<Stopping<Proc>>& all, int sig, int ms) {
  for (auto& one : all) one.signal(sig);
  const auto end = Clock::now() + milliseconds(ms);
  bool ended = true;
  for (const auto& one : all) ended = one.ended_by(end) && ended;
  return ended;
}

// ---- typing ----

// Enter sends \r; the terminal turns it into \n for programs that expect that.
std::string as_keys(const std::string& text) {
  std::string keys;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
    keys.push_back(text[i] == '\n' ? '\r' : text[i]);
  }
  return keys;
}

// Whether the terminal would drop part of what is typed: it hands over whole lines, and one is too long.
bool would_be_cut(int fd, const std::string& keys) {
  termios t{};
  if (tcgetattr(fd, &t) != 0 || !(t.c_lflag & ICANON)) return false;
  for (size_t pos = 0; pos < keys.size();) {
    const size_t end = std::min(keys.find('\r', pos), keys.size());
    if (end - pos > kMaxTypedLine) return true;
    pos = end + 1;
  }
  return false;
}

// Writes all of it within two seconds. Returns an error, or "".
std::string send_keys(int fd, const std::string& keys) {
  const auto deadline = Clock::now() + milliseconds(2000);
  size_t sent = 0;
  while (sent < keys.size()) {
    const ssize_t n = write(fd, keys.data() + sent, keys.size() - sent);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return std::string("Couldn't send the input: ") + std::strerror(errno);
    if (Clock::now() >= deadline)
      return "Only the first " + std::to_string(sent) + " of " + std::to_string(keys.size()) +
             " bytes were sent: the program isn't reading its input.";
    std::this_thread::sleep_for(milliseconds(5));
  }
  return "";
}

// Types into a terminal. Returns an error, or "".
std::string type_into(int fd, const std::string& text) {
  if (fd < 0) return "Nothing was sent: its terminal is closed.";
  const std::string keys = as_keys(text);
  if (would_be_cut(fd, keys))
    return "Nothing was sent: this program reads whole lines, and the terminal drops part of any line over " +
           std::to_string(kMaxTypedLine) + " bytes. Use shorter lines, or put the text in a file.";
  return send_keys(fd, keys);
}

// What happened while the model's `process` call was carried out.
struct Outcome {
  std::string problem;  // why the input wasn't (all) sent
  bool waited = true;   // false if the user interrupted the wait
};

// Types the input, if any, and waits for what it asks to see.
template <class Proc>
Outcome type_and_wait(Proc& p, const Value& in, long wait_ms, const std::atomic<bool>* cancel,
                      const std::atomic<bool>* stop_waiting) {
  const std::string& input = in["input"].as_str();
  // A program with a terminal may be waiting for input, so a check that didn't ask to wait doesn't wait for more output.
  const bool waits_by_default = input.empty() && (!in.find("wait_ms") || in["wait_ms"].is_null());
  size_t since = 0;
  bool had_exited = false;
  int fd = -1;
  {
    // A copy, so the reader can keep reading (and close its own) while we type.
    std::lock_guard<std::mutex> g(p.mu);
    since = input.empty() ? p.seen : p.total;
    had_exited = p.exited;
    if (!input.empty() && p.fd >= 0) fd = fcntl(p.fd, F_DUPFD_CLOEXEC, 0);
  }
  Outcome outcome;
  if (!input.empty()) {
    outcome.problem = type_into(fd, input);
    if (fd >= 0) close(fd);
  }
  if (outcome.problem.empty())
    outcome.waited = p.wait(milliseconds(wait_ms), cancel, [&] {
      return p.ended || (p.exited && !had_exited) || (p.tty && (p.quiet(since) || (waits_by_default && p.idle()))) ||
             (stop_waiting && stop_waiting->load());
    });
  return outcome;
}

// ---- leaving processes running ----

// Cuts a forked drainer loose: its own session, default signals, and none of our files but `out` and `log`, or
// whoever started serane would wait for them to close. Only system calls: this is a fork of a threaded program.
void isolate_drainer(int out, int log) {
  setsid();
  sigset_t none;
  sigemptyset(&none);
  sigprocmask(SIG_SETMASK, &none, nullptr);
  signal(SIGTERM, SIG_DFL);
  signal(SIGHUP, SIG_IGN);
  signal(SIGINT, SIG_IGN);
  const int null = open("/dev/null", O_RDWR);
  for (int fd = 0; fd <= 2; ++fd) dup2(null, fd);
  const long most = std::min(sysconf(_SC_OPEN_MAX), 65536L);
  for (int fd = 3; fd < most; ++fd)
    if (fd != out && fd != log) close(fd);
  if (chdir("/") != 0) {}
}

// Copies what a process we leave behind prints to its log, until it closes its output: without a reader, it
// would die of SIGPIPE at its next line.
[[noreturn]] void drain(int out, int log, size_t room) {
  isolate_drainer(out, log);
  fcntl(out, F_SETFL, fcntl(out, F_GETFL) & ~O_NONBLOCK);
  char buf[16384];
  for (;;) {
    const ssize_t n = read(out, buf, sizeof buf);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) _exit(0);
    const size_t keep = std::min(static_cast<size_t>(n), room);
    if (log >= 0) write_fd(log, {buf, keep});
    room -= keep;  // past the limit it is still read, only not kept
  }
}

// Takes a running background process's output away from its reader thread. Returns a copy of the descriptor,
// or -1 if this process can't be left behind.
template <class Proc>
int take_output(Proc& p) {
  std::unique_lock<std::mutex> lk(p.mu);
  if (!p.background || p.ended || p.tty || p.fd < 0) return -1;
  const int fd = fcntl(p.fd, F_DUPFD_CLOEXEC, 3);
  if (fd < 0) return -1;
  p.give_up();  // the reader's copy; what it hasn't read stays for drain()
  if (!p.cv.wait_for(lk, milliseconds(1000), [&] { return p.ended; })) {
    close(fd);
    return -1;
  }
  p.flush_line();
  return fd;
}

// ---- signals ----

// The signals that aren't ignored (as they are under nohup, for example). False if there are none.
bool catchable(const std::vector<int>& signals, sigset_t& set) {
  sigemptyset(&set);
  bool any = false;
  for (int sig : signals) {
    struct sigaction sa {};
    if (sigaction(sig, nullptr, &sa) != 0 || sa.sa_handler == SIG_IGN) continue;
    sigaddset(&set, sig);
    any = true;
  }
  return any;
}

// Ends this process the way `sig` would have.
[[noreturn]] void die_of(int sig) {
  signal(sig, SIG_DFL);
  sigset_t one;
  sigemptyset(&one);
  sigaddset(&one, sig);
  pthread_sigmask(SIG_UNBLOCK, &one, nullptr);
  raise(sig);
  _exit(128 + sig);
}

}  // namespace

void Processes::stop_procs(const std::vector<std::shared_ptr<Proc>>& procs, int grace_ms) {
  const auto deadline = Clock::now() + milliseconds(grace_ms);
  std::vector<Stopping<Proc>> all;
  for (const auto& p : procs) all.push_back({p});
  bool done = grace_ms > 0 && signal_and_wait(all, SIGTERM, grace_ms);
  // Twice, in case something was started while the first pass went through the list.
  for (int i = 0; i < 2 && !done; ++i) done = signal_and_wait(all, SIGKILL, 500);
  for (auto& one : all) {
    one.abandon_output();
    one.kill_stragglers(deadline);
  }
}

ToolResult Processes::control(const Value& in, const std::atomic<bool>* cancel, const std::atomic<bool>* stop_waiting) {
  if (std::string no = refuse(in); !no.empty()) return err(no);
  const int id = get_id(in);
  const std::string name = "process " + std::to_string(id);
  const auto p = find(id);
  if (!p) {
    std::lock_guard<std::mutex> g(mu_);
    for (const auto& old : ended_)
      if (old.id == id) return {old.summary, false, Value()};
    return err("There is no " + name + ".");
  }

  ToolResult bad_wait;
  long wait_ms = 0;
  get_wait(in, in["input"].as_str().empty() ? kCheckWaitMs : kTerminalWaitMs, wait_ms, bad_wait);
  Outcome outcome;
  if (in["stop"].as_bool()) stop_procs({p}, kStopGraceMs);
  else outcome = type_and_wait(*p, in, wait_ms, cancel, stop_waiting);

  std::unique_lock<std::mutex> lk(p->mu);
  ToolResult res;
  bool recognized = false;
  res.verification = verification(*p, &recognized);
  const bool preview = recognized && outcome.problem.empty() && outcome.waited;
  res.text = p->take(preview ? std::string_view(res.verification) : std::string_view());
  if (res.text.empty()) res.text = "(no new output)";
  if (!outcome.problem.empty()) res.text += "\n[" + outcome.problem + "]";
  if (!outcome.waited) res.text += "\n[wait interrupted by user]";
  res.text += "\n[" + name + ": " + p->status() + p->log_note() + "]";
  const bool news_of_failure = p->exited && !p->told_exit && !p->stopped && p->code != 0;
  res.is_error = !outcome.problem.empty() || !outcome.waited || news_of_failure;
  p->told_exit = p->exited;
  const bool ended = p->ended;
  if (!ended) res.process = p->id;
  else if (!p->stopped) res.exit_code = p->code;
  lk.unlock();
  if (ended) retire(p);
  return res;
}

bool Processes::stop(int id) {
  const auto p = find(id);
  if (!p) return false;
  stop_procs({p}, kStopGraceMs);
  return true;  // news() tells the model
}

std::vector<std::string> Processes::leave_running() {
  std::vector<std::string> out;
  for (const auto& p : snapshot()) {
    const int fd = take_output(*p);
    if (fd < 0) continue;
    if (p->reader.joinable()) p->reader.join();
    const pid_t drainer = fork();
    if (drainer == 0) drain(fd, p->log_failed ? -1 : p->log_fd, kMaxLog - std::min(p->log_size, kMaxLog));
    close(fd);
    if (drainer < 0) {  // nobody would read its output
      kill_session(p->pid, SIGKILL);
      continue;
    }
    const std::string log = p->log_failed ? "" : p->log_path(".log");
    if (!log.empty()) {
      std::lock_guard<std::mutex> g(logs_->mu);
      logs_->kept.insert(log);
    }
    out.push_back(p->label() + (log.empty() ? "" : ", output in " + log) + ", stop it with: kill -- -" + std::to_string(p->pid));
    std::lock_guard<std::mutex> g(mu_);
    std::erase(procs_, p);
  }
  return out;
}

size_t Processes::stop_all() {
  const auto procs = snapshot();
  stop_procs(procs, kStopGraceMs);
  size_t running = 0;
  for (const auto& p : procs) {
    std::unique_lock<std::mutex> lk(p->mu);
    running += p->stopped;
    const bool ended = p->ended;
    lk.unlock();
    if (ended) retire(p);
  }
  std::lock_guard<std::mutex> g(mu_);
  ended_.clear();
  announce_ = false;
  {
    std::lock_guard<std::mutex> checks(verification_mu_);
    verification_history_.clear();
    verification_events_.clear();
  }
  logs_->remove();
  return running;
}

void stop_all_processes() {
  std::vector<std::shared_ptr<Processes::Proc>> procs;
  std::vector<std::shared_ptr<Processes::Logs>> logs;
  {
    std::lock_guard<std::mutex> all(g_all_mu);
    for (Processes* owner : all_processes()) {
      std::lock_guard<std::mutex> g(owner->mu_);
      owner->closing_ = true;
      procs.insert(procs.end(), owner->procs_.begin(), owner->procs_.end());
      logs.push_back(owner->logs_);
    }
  }
  Processes::stop_procs(procs, kStopGraceMs);
  for (const auto& log : logs) log->remove();
}

void stop_processes_on(std::vector<int> signals) {
  sigset_t set;
  if (!catchable(signals, set)) return;
  pthread_sigmask(SIG_BLOCK, &set, nullptr);  // threads started later inherit this; children don't
  std::thread([set] {
    int sig = 0;
    while (sigwait(&set, &sig) != 0) {}
    restore_terminal();
    stop_all_processes();
    die_of(sig);
  }).detach();
}

}  // namespace ax
