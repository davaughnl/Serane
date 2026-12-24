// What the process tool's source files share (process*.cpp); not for anything else.
#pragma once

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
#include "shell_policy.hpp"

namespace ax {

using json::Value;

namespace process_detail {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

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

inline ToolResult err(std::string msg) { return {std::move(msg), true, Value()}; }

size_t unfinished_utf8(const std::string& s);
std::string fold_repeats(const std::string& text);
bool write_fd(int fd, std::string_view s);
std::vector<pid_t> session_members(pid_t session);
void kill_session(pid_t session, int sig);
bool has_exited(pid_t pid, bool block, int& code);
bool open_terminal(int& master, int& slave, std::string& path);
bool get_wait(const Value& in, long fallback, long& out, ToolResult& e);
bool get_flag(const Value& in, const char* key, bool& out, ToolResult& e);
int get_id(const Value& in);
std::string short_command(const std::string& cmd);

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

// Every Processes object, for stopping them all on a signal. Guarded by g_all_mu.
extern std::mutex g_all_mu;
std::set<Processes*>& all_processes();

}  // namespace process_detail

using namespace process_detail;

// ---------------------------------------------------------------- one command

// A private folder, made when the first log is needed.
struct Processes::Logs {
  std::mutex mu;
  std::string dir;
  bool failed = false;
  std::set<std::string> kept;  // files that remove() leaves, for processes that outlive us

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
    if (!dir.empty() && kept.empty()) fs::remove_all(dir, ec);
    else if (!dir.empty())
      for (const auto& file : fs::directory_iterator(dir, ec))
        if (!kept.count(file.path().string())) fs::remove_all(file.path(), ec);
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
  bool watched = false;      // someone was told of its log; see views()
  size_t total = 0, seen = 0;  // bytes read; of those, how many were reported
  size_t added = 0;            // bytes of text made from them
  Clock::time_point last_output;
  TtyCleaner cleaner;
  Window fresh;
  std::function<void(std::string_view)> live;  // also gets the output, until bash returns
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

  // For a watcher: what is left of its output, and how it ended. Call with mu held.
  void write_end() {
    if (!log_failed) {
      std::string rest;
      cleaner.flush(rest);
      add(rest);
    }
    const int f = open((log_path(".log") + ".end").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (f < 0) return;
    write_fd(f, status());
    close(f);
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
        calls->handle_next(handler, cancel);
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

}  // namespace ax
