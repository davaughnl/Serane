#include "process.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#endif

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <set>
#include <system_error>
#include <thread>

#include "calls.hpp"
#include "composer.hpp"
#include "fold.hpp"
#include "rpc.hpp"

namespace fs = std::filesystem;

namespace ax {

using json::Value;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

namespace {

// Bytes of new output shown from each end. Whatever the model is shown stays in the conversation and goes
// with every later request; the rest is in a log file that it can search or read part of.
constexpr size_t kHalfResult = 5000;
constexpr size_t kMaxLog = 16 << 20;        // the start of the output, in N.log
constexpr size_t kMaxRecent = 1 << 20;      // past that, the end of it, in N-recent.log
constexpr size_t kMaxKept = 16 << 20;       // a result from keep()
constexpr size_t kMaxKeptFiles = 20;
constexpr size_t kMaxRunning = 16;
constexpr size_t kMaxEnded = 20;
constexpr size_t kMaxTypedLine = 1000;      // macOS drops what doesn't fit in 1024 bytes
constexpr long kMaxWaitMs = 600000;
constexpr long kBashWaitMs = 120000;
constexpr long kTerminalWaitMs = 10000;
// How long checking on a process waits by default for it to end, or with a terminal, to go quiet. Returning
// at once only has the model ask again, and every request sends the whole conversation again.
constexpr long kCheckWaitMs = 30000;
constexpr milliseconds kQuiet{1000};        // a terminal program this quiet is probably waiting for input
constexpr milliseconds kCloseGrace{50};     // output usually closes right after the exit
constexpr int kStopGraceMs = 2000;

ToolResult err(std::string msg) { return {std::move(msg), true, Value()}; }

// How many bytes at the end are the start of an unfinished UTF-8 character.
size_t unfinished_utf8(const std::string& s) {
  for (size_t n = 1; n <= 3 && n <= s.size(); ++n) {
    const unsigned char c = static_cast<unsigned char>(s[s.size() - n]);
    if ((c & 0xC0) == 0x80) continue;
    const size_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
    return need > n ? n : 0;
  }
  return 0;
}

// Runs of 3 or more identical lines become the line once and a count, like
// caveman's repetition folding, when that is shorter. Blank lines are left alone.
std::string fold_repeats(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  size_t pos = 0;
  while (pos < text.size()) {
    size_t end = text.find('\n', pos);
    if (end == std::string::npos) {  // the last, unfinished line
      out.append(text, pos, std::string::npos);
      break;
    }
    const std::string_view line(text.data() + pos, end - pos);
    size_t next = end + 1, run = 1;
    while (next + line.size() < text.size() && text[next + line.size()] == '\n' &&
           std::string_view(text.data() + next, line.size()) == line) {
      next += line.size() + 1;
      ++run;
    }
    out.append(line);
    out += '\n';
    const std::string note = "... [the line above repeats " + std::to_string(run - 1) + " more times] ...\n";
    if (run >= 3 && line.find_first_not_of(" \t") != std::string_view::npos && note.size() < (run - 1) * (line.size() + 1))
      out += note;
    else
      for (size_t i = 1; i < run; ++i) (out.append(line)) += '\n';
    pos = next;
  }
  return out;
}

constexpr size_t kMaxNotable = 2500;      // bytes of notable lines kept from a dropped middle
constexpr size_t kMaxNotableLines = 40;
constexpr size_t kMaxNotableLine = 300;   // each is clipped to this
constexpr size_t kAlignSlack = 500;       // how far a cut may move to land on a line start

// Output since the last report: the start and the end of it, and lines from
// the dropped middle that mention errors or warnings.
struct Window {
  std::string head, tail;
  size_t dropped = 0;
  std::string notable;             // kept lines from what was dropped, each ending in \n
  size_t notable_lines = 0, notable_more = 0;

  void add(std::string_view s) {
    const size_t n = std::min(s.size(), tail.empty() ? kHalfResult - std::min(head.size(), kHalfResult) : 0);
    head.append(s.substr(0, n));
    tail.append(s.substr(n));
    if (tail.size() > 4 * kHalfResult) trim();
  }
  void keep_notable(std::string_view gone) {
    for (size_t pos = 0; pos < gone.size();) {
      size_t end = gone.find('\n', pos);
      if (end == std::string_view::npos) end = gone.size();
      std::string_view line = gone.substr(pos, end - pos);
      pos = end + 1;
      if (!notable_line(line)) continue;
      std::string kept(line.substr(0, kMaxNotableLine));
      kept.resize(kept.size() - unfinished_utf8(kept));
      if (kept.size() < line.size()) kept += "…";
      kept += '\n';
      if (notable.find(kept) != std::string::npos) continue;  // already kept, word for word
      if (notable_lines >= kMaxNotableLines || notable.size() + kept.size() > kMaxNotable) {
        ++notable_more;
        continue;
      }
      notable += kept;
      ++notable_lines;
    }
  }
  void trim() {
    if (tail.size() <= kHalfResult) return;
    size_t cut = tail.size() - kHalfResult;
    // Drop whole lines, so the end that is kept starts at a line.
    const size_t nl = tail.find('\n', cut);
    if (nl != std::string::npos && nl - cut < kAlignSlack) cut = nl + 1;
    keep_notable(std::string_view(tail).substr(0, cut));
    dropped += cut;
    tail.erase(0, cut);
  }
  std::string take(bool all) {
    trim();
    std::string out = fold_repeats(head);
    if (dropped) {
      out += "\n\n... [" + std::to_string(dropped) + " characters truncated] ...\n";
      if (!notable.empty()) {
        out += "... [lines from them that mention errors or warnings" +
               (notable_more ? ", with " + std::to_string(notable_more) + " more left out" : std::string()) +
               ":] ...\n" + notable + "... [the end of the output:] ...\n";
      }
      out += "\n";
    }
    out += fold_repeats(tail);
    *this = Window{};
    if (const size_t n = all ? 0 : unfinished_utf8(out)) {
      head = out.substr(out.size() - n);
      out.resize(out.size() - n);
    }
    return out;
  }
};

bool write_fd(int fd, std::string_view s) {
  while (!s.empty()) {
    const ssize_t n = write(fd, s.data(), s.size());
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    s.remove_prefix(static_cast<size_t>(n));
  }
  return true;
}

// Processes in a session. Whatever process group they are in, they share its id.
std::vector<pid_t> session_members(pid_t session) {
  std::vector<pid_t> out;
  auto check = [&](pid_t pid) {
    if (pid > 0 && pid != getpid() && getsid(pid) == session) out.push_back(pid);
  };
#if defined(__APPLE__)
  std::vector<pid_t> all(static_cast<size_t>(std::max(proc_listallpids(nullptr, 0), 0)) + 256);
  const int n = proc_listallpids(all.data(), static_cast<int>(all.size() * sizeof(pid_t)));
  for (int i = 0; i < n; ++i) check(all[static_cast<size_t>(i)]);
#else
  if (DIR* d = opendir("/proc")) {
    while (const dirent* e = readdir(d)) check(static_cast<pid_t>(std::atol(e->d_name)));
    closedir(d);
  }
#endif
  return out;
}

void kill_session(pid_t session, int sig) {
  // The leader first, so a shell can't start the next command when its current one dies.
  kill(session, sig);
  for (pid_t pid : session_members(session))
    if (pid != session) kill(pid, sig);
}

// Whether the child has exited, without reaping it.
bool has_exited(pid_t pid, bool block, int& code) {
  siginfo_t si{};
  int rc;
  do rc = waitid(P_PID, static_cast<id_t>(pid), &si, WEXITED | WNOWAIT | (block ? 0 : WNOHANG));
  while (rc < 0 && errno == EINTR);
  if (rc == 0 && si.si_pid == 0) return false;
  code = rc < 0 ? 127 : si.si_code == CLD_EXITED ? si.si_status : 128 + si.si_status;
  return true;
}

// A terminal: our end, and the program's end with its path. False on failure.
bool open_terminal(int& master, int& slave, std::string& path) {
  master = posix_openpt(O_RDWR | O_NOCTTY);
  if (master < 0) return false;
  char name[256];
  if (grantpt(master) == 0 && unlockpt(master) == 0 && ptsname_r(master, name, sizeof name) == 0) {
    fcntl(master, F_SETFD, FD_CLOEXEC);
    slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (slave >= 0) {
      winsize ws{};
      ws.ws_row = 40;
      ws.ws_col = 120;
      ioctl(slave, TIOCSWINSZ, &ws);
      path = name;
      return true;
    }
  }
  close(master);
  return false;
}

// Parameters. Each returns false with `e` set if the value has the wrong type.
bool get_wait(const Value& in, long fallback, long& out, ToolResult& e) {
  const Value* v = in.find("wait_ms");
  out = fallback;
  if (!v || v->is_null()) return true;
  if (!v->is_number() || !std::isfinite(v->as_num())) {
    e = err("parameter 'wait_ms' must be a number");
    return false;
  }
  out = static_cast<long>(std::clamp(v->as_num(), 0.0, static_cast<double>(kMaxWaitMs)));
  return true;
}

bool get_flag(const Value& in, const char* key, bool& out, ToolResult& e) {
  const Value* v = in.find(key);
  out = false;
  if (!v || v->is_null()) return true;
  if (!v->is_bool()) {
    e = err(std::string("parameter '") + key + "' must be true or false");
    return false;
  }
  out = v->as_bool();
  return true;
}

int get_id(const Value& in) {
  const double id = in["id"].as_num(0);
  return id >= 1 && id <= 1e9 && id == std::floor(id) ? static_cast<int>(id) : 0;
}

std::string short_command(const std::string& cmd) {
  std::string s = cmd.substr(0, cmd.find('\n'));
  if (s.size() > 80) {
    s.resize(80);
    s.resize(s.size() - unfinished_utf8(s));
  }
  return s.size() < cmd.size() ? s + "…" : s;
}

}  // namespace

// ---------------------------------------------------------------- terminal text

void TtyCleaner::feed(std::string_view in, std::string& out) {
  for (const char ch : in) {
    const unsigned char c = static_cast<unsigned char>(ch);
    switch (state_) {
      case State::Escape:
        state_ = c == '[' ? State::Csi
                 : c == ']' || c == 'P' || c == 'X' || c == '^' || c == '_' ? State::String
                 : c >= 0x20 && c <= 0x2F ? State::Charset : State::Text;
        continue;
      case State::Charset:
        if (c < 0x20 || c > 0x2F) state_ = State::Text;
        continue;
      case State::Csi:
        if (c >= 0x40 && c <= 0x7E) state_ = State::Text;
        else if (c == 0x1B) state_ = State::Escape;
        continue;
      case State::String:
        if (c == 0x07) state_ = State::Text;
        else if (c == 0x1B) state_ = State::StringEscape;
        continue;
      case State::StringEscape:
        state_ = c == '\\' ? State::Text : State::String;
        continue;
      case State::Text:
        break;
    }
    if (c == 0x1B) {
      state_ = State::Escape;
    } else if (c == '\r') {
      cr_ = true;
    } else if (c == '\n') {
      if (cr_ && keep_crlf_) line_.push_back('\r');  // a line ending, not a redraw
      cr_ = false;
      line_.push_back('\n');
      flush(out);
    } else if (c == '\b') {
      while (!line_.empty() && (static_cast<unsigned char>(line_.back()) & 0xC0) == 0x80) line_.pop_back();
      if (!line_.empty()) line_.pop_back();
    } else if (c == '\t' || (c >= 0x20 && c != 0x7F)) {
      if (cr_) line_.clear();
      cr_ = false;
      line_.push_back(ch);
      if (line_.size() >= 4096 && !unfinished_utf8(line_)) flush(out);
    }
  }
}

void TtyCleaner::flush(std::string& out) {
  out += line_;
  line_.clear();
}

// ---------------------------------------------------------------- one command

// A private folder, made when the first log is needed.
struct Processes::Logs {
  std::mutex mu;
  std::string dir;
  bool failed = false;

  std::string get() {
    std::lock_guard<std::mutex> g(mu);
    if (!dir.empty() || failed) return dir;
    const char* tmp = std::getenv("TMPDIR");
    std::string path = std::string(tmp && tmp[0] == '/' ? tmp : "/tmp") + "/ax-XXXXXX";
    std::error_code ec;
    if (mkdtemp(path.data())) dir = fs::canonical(path, ec).string();
    failed = dir.empty() || ec;
    return dir;
  }
  std::string peek() {
    std::lock_guard<std::mutex> g(mu);
    return dir;
  }
  void remove() {
    std::lock_guard<std::mutex> g(mu);
    std::error_code ec;
    if (!dir.empty()) fs::remove_all(dir, ec);
    dir.clear();
  }
};

struct Processes::Proc {
  // Fixed once started.
  int id = 0;
  std::string command;
  bool tty = false;
  bool preview = false;
  pid_t pid = -1;
  int wake[2] = {-1, -1};  // closing wake[1] makes the reader give up on the output
  std::shared_ptr<Logs> logs;
  std::shared_ptr<const Processes::Listener> listener;
  Clock::time_point started = Clock::now();
  std::thread reader;

  std::mutex mu;  // for everything below
  std::condition_variable cv;
  int fd = -1;            // its output, or our end of its terminal; closed by the reader
  bool exited = false;    // the command itself
  bool ended = false;     // it exited, its output closed, and it was reaped
  int code = 0;
  bool background = false;   // the model knows it by number
  bool told_exit = false;    // the model knows the exit code
  bool stopped = false;      // by us
  size_t total = 0, seen = 0;  // bytes read; of those, how many were reported
  size_t added = 0;            // bytes of text made from them
  Clock::time_point last_output;
  TtyCleaner cleaner;
  Window fresh;
  std::string last_line;   // the last one that isn't empty
  bool line_done = false;  // last_line is complete

  int log_fd = -1;
  bool log_started = false, log_failed = false;
  size_t log_size = 0, log_dropped = 0;
  std::string recent;
  std::unique_ptr<VerificationOutput> checks;

  ~Proc() {
    if (reader.joinable()) reader.detach();  // only if a start failed half way
    for (int f : {fd, wake[0], wake[1], log_fd})
      if (f >= 0) close(f);
  }

  std::string log_path(const char* suffix) const {
    const std::string dir = logs->peek();
    return dir.empty() ? "" : dir + "/" + std::to_string(id) + suffix;
  }

  void start_log() {
    if (log_started) return;
    log_started = true;
    const std::string dir = logs->get();
    if (!dir.empty())
      log_fd = open(log_path(".log").c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    log_failed = log_fd < 0;
    write_log(fresh.head);
    write_log(fresh.tail);
  }

  void write_log(std::string_view s) {
    if (log_failed) return;
    const size_t n = std::min(s.size(), kMaxLog - log_size);
    if (!write_fd(log_fd, s.substr(0, n))) log_failed = true;
    log_size += n;
    recent.append(s.substr(n));
    if (recent.size() > 2 * kMaxRecent) trim_recent();
  }

  // Stops reading output that something else still has open. Call with mu held.
  void give_up() {
    if (wake[1] >= 0) close(wake[1]);
    wake[1] = -1;
  }

  void trim_recent() {
    if (recent.size() <= kMaxRecent) return;
    log_dropped += recent.size() - kMaxRecent;
    recent.erase(0, recent.size() - kMaxRecent);
  }

  void add(std::string_view s) {
    if (s.empty()) return;
    added += s.size();
    if (checks) checks->feed(s);
    // Before anything is dropped from the window.
    if (!log_started && fresh.head.size() + fresh.tail.size() + s.size() > 2 * kHalfResult) start_log();
    fresh.add(s);
    if (log_started) write_log(s);
    const size_t end = s.find_last_not_of("\r\n");
    if (end == std::string_view::npos) return;
    const size_t nl = s.find_last_of('\n', end);
    const size_t start = nl == std::string_view::npos ? 0 : nl + 1;
    const std::string_view piece = s.substr(start, end + 1 - start);
    if (start > 0 || line_done) last_line.clear();
    last_line.append(piece.substr(piece.size() > 200 ? piece.size() - 200 : 0));
    if (last_line.size() > 200) last_line.erase(0, last_line.size() - 200);
    line_done = s.back() == '\n';
  }

  // Where the whole output is, for the model ("" if it is all in the result).
  std::string log_note() {
    if (!log_started) return "";
    if (log_failed) return "; its output couldn't be saved in full";
    if (recent.empty()) return "; full output: " + log_path(".log");
    trim_recent();
    const std::string path = log_path("-recent.log");
    const int f = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    const bool ok = f >= 0 && write_fd(f, recent);
    if (f >= 0) close(f);
    return "; start of the output: " + log_path(".log") + (ok ? ", the most recent: " + path : "") +
           (log_dropped ? " (" + std::to_string(log_dropped) + " bytes between them weren't kept)" : "");
  }

  std::string status() const {
    if (stopped && ended) return "stopped";
    if (ended) return "ended with exit code " + std::to_string(code);
    if (exited)
      return "the command exited with code " + std::to_string(code) +
             ", but background jobs it started still have its output open";
    return tty ? "running in a terminal" : "still running";
  }

  // New output, if any. Call with mu held.
  std::string take(std::string_view diagnostics = {}) {
    {
      std::string rest;
      cleaner.flush(rest);
      add(rest);
    }
    const size_t new_bytes = total - seen;
    seen = total;
    std::string output = fresh.take(ended);
    if (!preview || diagnostics.empty() || diagnostics.size() > 2800 ||
        !log_started || log_failed || log_size != added || new_bytes <= 2 * kHalfResult)
      return output;
    return "[Build output preview. Search the full log below, or use read_file with offset and limit.]\n" +
           std::string(diagnostics);
  }
  bool quiet(size_t since) const { return total > since && idle(); }
  bool idle() const { return Clock::now() - last_output >= kQuiet; }

  // Waits until done() (checked with mu held) or the time is up. Returns false if cancelled.
  // Handles `calls` meanwhile, if there are any; that doesn't count towards the time, since the
  // user may have to approve them.
  template <class F>
  bool wait(milliseconds ms, const std::atomic<bool>* cancel, F done, CallServer* calls = nullptr,
            const CallServer::Handler& handler = {}) {
    auto end = Clock::now() + ms;
    std::unique_lock<std::mutex> lk(mu);
    while (!done()) {
      if (cancel && cancel->load()) return false;
      if (calls && calls->waiting()) {  // notify() needs mu, so one that comes after this isn't missed
        lk.unlock();
        const auto start = Clock::now();
        calls->handle_next(handler);
        end += Clock::now() - start;
        lk.lock();
        continue;
      }
      const auto now = Clock::now();
      if (now >= end) break;
      cv.wait_until(lk, std::min(end, now + milliseconds(50)));
    }
    if (exited && !ended) cv.wait_for(lk, kCloseGrace, [&] { return ended; });
    return true;
  }
};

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
  p->cv.notify_all();
}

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
std::mutex g_all_mu;
std::set<Processes*>& all_processes() {
  static auto* all = new std::set<Processes*>;  // never destroyed: the signal thread may still use it
  return *all;
}
}  // namespace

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
  if (!counted) return path;  // small, and gone when gx exits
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
    for (const char* suffix : {".log", "-recent.log"})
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
    // Without a server, `gx mcp call` says why it can't work.
    spec.env.emplace_back("GX_BIN", own_path());
    if (!tty) spec.env.emplace_back("GX_CALLS", calls ? calls->address() : kNoCalls);
  }
  {
    std::lock_guard<std::mutex> g(mu_);
    if (closing_) return err("gx is exiting");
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
    calls.reset();
    stop_procs({p}, 0);
    std::string text;
    {
      std::lock_guard<std::mutex> g(p->mu);
      text = p->take();
    }
    retire(p);
    return err(text + "\n[command interrupted by user]");
  }

  const bool called = calls && (calls->used() || p->command.find("mcp call") != std::string::npos);
  calls.reset();  // before taking mu, which its thread may be waiting for
  std::unique_lock<std::mutex> lk(p->mu);
  ToolResult res;
  res.is_error = p->exited && p->code != 0;
  if (!p->ended) {
    p->start_log();
    p->background = true;
    p->told_exit = p->exited;
    res.text = p->take();
    if (res.text.empty()) res.text = "(no output yet)";
    res.text += "\n[process " + std::to_string(p->id) + ": " + p->status() + p->log_note() + "]";
    if (!p->exited && ctx.stop_waiting && ctx.stop_waiting->load())
      res.text += "\n[the user sent a message, so gx stopped waiting]";
    if (!p->exited && called) res.text += "\n[it can't call MCP tools any more]";
    return res;
  }
  bool recognized = false;
  res.verification = verification(*p, &recognized);
  res.text = p->take(recognized ? std::string_view(res.verification) : std::string_view());
  if (res.text.empty()) res.text = "(no output)";
  if (const std::string note = p->log_note(); !note.empty()) res.text += "\n[" + note.substr(2) + "]";
  if (p->code != 0) res.text += "\n[exit code: " + std::to_string(p->code) + "]";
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
  lk.unlock();
  if (ended) retire(p);
  return res;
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
  return out.empty() ? "" : "[gx] Processes:" + out;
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

bool Processes::stop(int id) {
  const auto p = find(id);
  if (!p) return false;
  stop_procs({p}, kStopGraceMs);
  return true;  // news() tells the model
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
