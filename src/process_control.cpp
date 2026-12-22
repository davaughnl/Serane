// Typing into processes, and stopping them.
#include "process_internal.hpp"

namespace ax {

void Processes::stop_procs(const std::vector<std::shared_ptr<Proc>>& procs, int grace_ms) {
  const auto deadline = Clock::now() + milliseconds(grace_ms);
  std::vector<std::set<pid_t>> members(procs.size());
  auto signal_all = [&](int sig) {
    for (size_t i = 0; i < procs.size(); ++i) {
      Proc& p = *procs[i];
      std::lock_guard<std::mutex> g(p.mu);
      if (p.ended) continue;
      p.stopped = true;
      bool any = !p.exited;
      for (pid_t pid : session_members(p.pid)) {
        members[i].insert(pid);
        any = any || pid != p.pid;
      }
      if (!any) {  // whatever has its output open left the session
        p.give_up();
        continue;
      }
      kill_session(p.pid, sig);
      if (sig == SIGTERM) {
        if (p.tty) kill_session(p.pid, SIGHUP);  // interactive shells ignore SIGTERM
        kill_session(p.pid, SIGCONT);            // a suspended process can't act on it
      }
    }
  };
  auto wait_all = [&](int ms) {
    const auto end = Clock::now() + milliseconds(ms);
    bool all = true;
    for (const auto& p : procs) {
      std::unique_lock<std::mutex> lk(p->mu);
      all = p->cv.wait_until(lk, end, [&] { return p->ended; }) && all;
    }
    return all;
  };
  bool done = false;
  if (grace_ms > 0) {
    signal_all(SIGTERM);
    done = wait_all(grace_ms);
  }
  // Twice, in case something was started while the first pass went through the list.
  for (int i = 0; i < 2 && !done; ++i) {
    signal_all(SIGKILL);
    done = wait_all(500);
  }
  for (size_t i = 0; i < procs.size(); ++i) {
    Proc& p = *procs[i];
    {
      // Something outside its session still has the output open. Stop reading it.
      std::unique_lock<std::mutex> lk(p.mu);
      if (!p.ended) {
        p.give_up();
        p.cv.wait_for(lk, milliseconds(1000), [&] { return p.ended; });
      }
    }
    // Jobs that weren't holding the output may still be shutting down. While one of
    // them is alive its session id can't be reused, so a match is still ours.
    auto left = [&] {
      for (auto it = members[i].begin(); it != members[i].end();)
        it = *it != p.pid && getsid(*it) == p.pid ? std::next(it) : members[i].erase(it);
      return !members[i].empty();
    };
    while (left() && Clock::now() < deadline) std::this_thread::sleep_for(milliseconds(10));
    for (pid_t pid : members[i])
      if (getsid(pid) == p.pid) kill(pid, SIGKILL);
  }
}

// ---------------------------------------------------------------- all commands

namespace {

// Types into a terminal. Returns an error, or "".
std::string type_into(int fd, const std::string& text) {
  // Enter sends \r; the terminal turns it into \n for programs that expect that.
  std::string keys;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
    keys.push_back(text[i] == '\n' ? '\r' : text[i]);
  }
  termios t{};
  if (tcgetattr(fd, &t) == 0 && (t.c_lflag & ICANON)) {
    for (size_t pos = 0; pos < keys.size();) {
      const size_t end = std::min(keys.find('\r', pos), keys.size());
      if (end - pos > kMaxTypedLine)
        return "Nothing was sent: this program reads whole lines, and the terminal drops part of any line over " +
               std::to_string(kMaxTypedLine) + " bytes. Use shorter lines, or put the text in a file.";
      pos = end + 1;
    }
  }
  size_t sent = 0;
  const auto end = Clock::now() + milliseconds(2000);
  while (sent < keys.size()) {
    const ssize_t n = write(fd, keys.data() + sent, keys.size() - sent);
    if (n > 0) sent += static_cast<size_t>(n);
    else if (n < 0 && errno == EINTR) continue;
    else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return std::string("Couldn't send the input: ") + std::strerror(errno);
    else if (Clock::now() >= end)
      return "Only the first " + std::to_string(sent) + " of " + std::to_string(keys.size()) +
             " bytes were sent: the program isn't reading its input.";
    else std::this_thread::sleep_for(milliseconds(5));
  }
  return "";
}

}  // namespace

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

  ToolResult e;
  const std::string& input = in["input"].as_str();
  long wait_ms = 0;
  get_wait(in, input.empty() ? kCheckWaitMs : kTerminalWaitMs, wait_ms, e);
  // A program with a terminal may be waiting for input, so a check that didn't ask to wait doesn't wait for more output.
  const bool waits_by_default = input.empty() && (!in.find("wait_ms") || in["wait_ms"].is_null());
  std::string problem;
  bool waited = true;
  if (in["stop"].as_bool()) {
    stop_procs({p}, kStopGraceMs);
  } else {
    size_t since = 0;
    bool had_exited = false;
    int fd = -1;
    {
      // A copy, so the reader can keep reading (and close its own) while we type.
      std::lock_guard<std::mutex> g(p->mu);
      since = input.empty() ? p->seen : p->total;
      had_exited = p->exited;
      if (!input.empty() && p->fd >= 0) fd = fcntl(p->fd, F_DUPFD_CLOEXEC, 0);
    }
    if (!input.empty()) {
      problem = fd < 0 ? "Nothing was sent: its terminal is closed." : type_into(fd, input);
      if (fd >= 0) close(fd);
    }
    if (problem.empty())
      waited = p->wait(milliseconds(wait_ms), cancel, [&] {
        return p->ended || (p->exited && !had_exited) || (p->tty && (p->quiet(since) || (waits_by_default && p->idle()))) ||
               (stop_waiting && stop_waiting->load());
      });
  }

  std::unique_lock<std::mutex> lk(p->mu);
  ToolResult res;
  bool recognized = false;
  res.verification = verification(*p, &recognized);
  res.text = p->take(recognized && problem.empty() && waited ? std::string_view(res.verification) : std::string_view());
  if (res.text.empty()) res.text = "(no new output)";
  if (!problem.empty()) res.text += "\n[" + problem + "]";
  if (!waited) res.text += "\n[wait interrupted by user]";
  res.text += "\n[" + name + ": " + p->status() + p->log_note() + "]";
  res.is_error = !problem.empty() || !waited || (p->exited && !p->told_exit && !p->stopped && p->code != 0);
  p->told_exit = p->exited;
  const bool ended = p->ended;
  if (ended && !p->stopped) res.exit_code = p->code;
  else if (!ended) res.process = p->id;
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

namespace {

// Copies what a process we leave behind prints to its log, until it closes its output: without a reader, it
// would die of SIGPIPE at its next line. This runs in a fork of a program with threads, so it only makes
// system calls, and it keeps none of our files open, or whoever started pikachu would wait for them to close.
[[noreturn]] void drain(int out, int log, size_t room) {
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
  fcntl(out, F_SETFL, fcntl(out, F_GETFL) & ~O_NONBLOCK);
  char buf[16384];
  for (;;) {
    const ssize_t n = read(out, buf, sizeof buf);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) _exit(0);
    const size_t keep = std::min(static_cast<size_t>(n), room);
    for (size_t done = 0; log >= 0 && done < keep;) {
      const ssize_t w = write(log, buf + done, keep - done);
      if (w > 0) done += static_cast<size_t>(w);
      else if (w == 0 || errno != EINTR) break;
    }
    room -= keep;  // past the limit it is still read, only not kept
  }
}

}  // namespace

std::vector<std::string> Processes::leave_running() {
  std::vector<std::shared_ptr<Proc>> procs;
  {
    std::lock_guard<std::mutex> g(mu_);
    procs = procs_;
  }
  std::vector<std::string> out;
  for (const auto& p : procs) {
    int fd = -1;
    {
      std::unique_lock<std::mutex> lk(p->mu);
      if (!p->background || p->ended || p->tty || p->fd < 0) continue;
      fd = fcntl(p->fd, F_DUPFD_CLOEXEC, 3);
      if (fd < 0) continue;
      p->give_up();  // the reader's copy; what it hasn't read stays for drain()
      if (!p->cv.wait_for(lk, milliseconds(1000), [&] { return p->ended; })) {
        close(fd);
        continue;
      }
      std::string rest;
      p->cleaner.flush(rest);
      p->add(rest);
    }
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
    out.push_back("process " + std::to_string(p->id) + " (" + short_command(p->command) + ")" +
                  (log.empty() ? "" : ", output in " + log) + ", stop it with: kill -- -" + std::to_string(p->pid));
    std::lock_guard<std::mutex> g(mu_);
    procs_.erase(std::remove(procs_.begin(), procs_.end(), p), procs_.end());
  }
  return out;
}

size_t Processes::stop_all() {
  std::vector<std::shared_ptr<Proc>> procs;
  {
    std::lock_guard<std::mutex> g(mu_);
    procs = procs_;
  }
  stop_procs(procs, kStopGraceMs);
  size_t running = 0;
  for (const auto& p : procs) {
    bool ended;
    {
      std::lock_guard<std::mutex> g(p->mu);
      running += p->stopped;
      ended = p->ended;
    }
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
    for (Processes* p : all_processes()) {
      std::lock_guard<std::mutex> g(p->mu_);
      p->closing_ = true;
      procs.insert(procs.end(), p->procs_.begin(), p->procs_.end());
      logs.push_back(p->logs_);
    }
  }
  Processes::stop_procs(procs, kStopGraceMs);
  for (const auto& l : logs) l->remove();
}

void stop_processes_on(std::vector<int> signals) {
  sigset_t set;
  sigemptyset(&set);
  bool any = false;
  for (int sig : signals) {
    struct sigaction sa {};
    if (sigaction(sig, nullptr, &sa) != 0 || sa.sa_handler == SIG_IGN) continue;  // for example, under nohup
    sigaddset(&set, sig);
    any = true;
  }
  if (!any) return;
  pthread_sigmask(SIG_BLOCK, &set, nullptr);  // threads started later inherit this; children don't
  std::thread([set] {
    int sig = 0;
    while (sigwait(&set, &sig) != 0) {}
    restore_terminal();
    stop_all_processes();
    signal(sig, SIG_DFL);
    sigset_t one;
    sigemptyset(&one);
    sigaddset(&one, sig);
    pthread_sigmask(SIG_UNBLOCK, &one, nullptr);
    raise(sig);
    _exit(128 + sig);
  }).detach();
}

}  // namespace ax
