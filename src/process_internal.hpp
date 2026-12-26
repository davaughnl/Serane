// Shared by process*.cpp only.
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

// Bytes of new output shown from each end. What the model is shown goes with every later request; the rest is in a log
// file that it can search or read part of.
constexpr size_t kHalfResult = 5000;
constexpr size_t kMaxLog = 16 << 20;    // the start of the output, in N.log
constexpr size_t kMaxRecent = 1 << 20;  // past that, the end of it, in N-recent.log
constexpr size_t kMaxKept = 16 << 20;   // a result from keep()
constexpr size_t kMaxKeptFiles = 20;
constexpr size_t kMaxRunning = 16;
constexpr size_t kMaxEnded = 20;
constexpr size_t kMaxTypedLine = 1000;  // macOS drops what doesn't fit in 1024 bytes
constexpr long kMaxWaitMs = 600000;
constexpr long kBashWaitMs = 120000;
constexpr long kTerminalWaitMs = 10000;
// A check waits this long by default for the process to end, or with a terminal, to go quiet. Returning at once only has
// the model ask again, and every request sends the whole conversation.
constexpr long kCheckWaitMs = 30000;
constexpr milliseconds kQuiet{1000};     // a terminal program this quiet is probably waiting for input
constexpr milliseconds kCloseGrace{50};  // output usually closes right after the exit
constexpr int kStopGraceMs = 2000;
constexpr size_t kMaxNotable = 2500;  // bytes of notable lines kept from a dropped middle
constexpr size_t kMaxNotableLines = 40;
constexpr size_t kMaxNotableLine = 300;  // each is clipped to this
constexpr size_t kAlignSlack = 500;      // how far a cut may move to land on a line start

inline ToolResult err(std::string msg) { return {std::move(msg), true, Value()}; }
// A file only we can read, never written through a symlink.
inline int create_file(const std::string& path, int flag) {
  return open(path.c_str(), O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | flag, 0600);
}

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

// Lines from dropped output which mention errors or warnings. Repeats are kept once; past the limits they are only counted.
struct Notable {
  std::string text;            // each line ends in \n
  size_t lines = 0, more = 0;  // kept, and left out for want of room

  void collect(std::string_view gone) {
    while (!gone.empty()) {
      const size_t end = std::min(gone.find('\n'), gone.size());
      const std::string_view line = gone.substr(0, end);
      gone.remove_prefix(std::min(end + 1, gone.size()));
      if (notable_line(line)) add(line);
    }
  }
  void add(std::string_view line) {
    // Clipped, without splitting a character.
    std::string kept(line.substr(0, kMaxNotableLine));
    kept.resize(kept.size() - unfinished_utf8(kept));
    if (kept.size() < line.size()) kept += "…";
    kept += '\n';
    if (text.find(kept) != std::string::npos) return;
    if (lines >= kMaxNotableLines || text.size() + kept.size() > kMaxNotable) {
      ++more;
      return;
    }
    text += kept;
    ++lines;
  }
  // What goes before the end of the output to show them, or "".
  std::string section() const {
    if (text.empty()) return "";
    const std::string left_out = more ? ", with " + std::to_string(more) + " more left out" : "";
    return "... [lines from them that mention errors or warnings" + left_out + ":] ...\n" + text +
           "... [the end of the output:] ...\n";
  }
};

// Output since the last report: its start and end, and the notable lines of the dropped middle.
struct Window {
  std::string head, tail;
  size_t dropped = 0;
  Notable notable;

  size_t size() const { return head.size() + tail.size(); }
  // The head fills first; once anything is in the tail, everything goes there.
  void add(std::string_view s) {
    const size_t room = tail.empty() && head.size() < kHalfResult ? kHalfResult - head.size() : 0;
    const size_t n = std::min(s.size(), room);
    head.append(s.substr(0, n));
    tail.append(s.substr(n));
    if (tail.size() > 4 * kHalfResult) trim();
  }
  void trim() {
    if (tail.size() <= kHalfResult) return;
    size_t cut = tail.size() - kHalfResult;
    // Drop whole lines, so the kept end starts at a line.
    const size_t nl = tail.find('\n', cut);
    if (nl != std::string::npos && nl - cut < kAlignSlack) cut = nl + 1;
    notable.collect(std::string_view(tail).substr(0, cut));
    dropped += cut;
    tail.erase(0, cut);
  }
  // Unless `all`, an unfinished UTF-8 character stays for next time.
  std::string take(bool all) {
    trim();
    std::string out = fold_repeats(head);
    if (dropped) out += "\n\n... [" + std::to_string(dropped) + " characters truncated] ...\n" + notable.section() + "\n";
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
  int fd = -1;  // its output, or our end of its terminal; closed by the reader
  bool exited = false;  // the command itself
  bool ended = false;   // it exited, its output closed, and it was reaped
  int code = 0;
  bool background = false;     // the model knows it by number
  bool told_exit = false;      // the model knows the exit code
  bool stopped = false;        // by us
  bool watched = false;        // someone was told of its log; see views()
  size_t total = 0, seen = 0;  // bytes read; of those, how many were reported
  size_t added = 0;            // bytes of text made from them
  Clock::time_point last_output;
  TtyCleaner cleaner;
  Window fresh;
  std::function<void(std::string_view)> live;  // also gets the output, until bash returns
  std::string last_line;                       // the last one that isn't empty
  bool line_done = false;                      // last_line is complete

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

  std::string label() const { return "process " + std::to_string(id) + " (" + short_command(command) + ")"; }

  std::string log_path(const char* suffix) const {
    const std::string dir = logs->peek();
    return dir.empty() ? "" : dir + "/" + std::to_string(id) + suffix;
  }

  void start_log() {
    if (log_started) return;
    log_started = true;
    logs->get();
    log_fd = create_file(log_path(".log"), O_EXCL);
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
    // The log must start before anything is dropped from the window.
    if (!log_started && fresh.size() + s.size() > 2 * kHalfResult) start_log();
    fresh.add(s);
    if (log_started) write_log(s);
    track_last_line(s);
  }

  // Keeps the end of the last line with anything on it, which may arrive in pieces.
  void track_last_line(std::string_view s) {
    constexpr size_t kShown = 200;
    const size_t end = s.find_last_not_of("\r\n");
    if (end == std::string_view::npos) return;
    const size_t nl = s.find_last_of('\n', end);
    const size_t start = nl == std::string_view::npos ? 0 : nl + 1;
    if (start > 0 || line_done) last_line.clear();
    last_line.append(s.substr(start, end + 1 - start));
    if (last_line.size() > kShown) last_line.erase(0, last_line.size() - kShown);
    line_done = s.back() == '\n';
  }

  void flush_line() {
    std::string rest;
    cleaner.flush(rest);
    add(rest);
  }

  // For a watcher: the rest of its output, and how it ended. Call with mu held.
  void write_end() {
    if (!log_failed) flush_line();
    const std::string log = log_path(".log");
    if (log.empty()) return;
    const int f = create_file(log + ".end", O_TRUNC);
    if (f < 0) return;
    write_fd(f, status());
    close(f);
  }

  // Writes the end of the output, kept in memory until asked for. Its path, or "" if it couldn't.
  std::string save_recent() {
    trim_recent();
    const std::string path = log_path("-recent.log");
    const int f = create_file(path, O_TRUNC);
    if (f < 0) return "";
    const bool ok = write_fd(f, recent);
    close(f);
    return ok ? path : "";
  }

  // Where the whole output is, for the model ("" if it is all in the result).
  std::string log_note() {
    if (!log_started) return "";
    if (log_failed) return "; its output couldn't be saved in full";
    if (recent.empty()) return "; full output: " + log_path(".log");
    const std::string path = save_recent();
    std::string note = "; start of the output: " + log_path(".log");
    if (!path.empty()) note += ", the most recent: " + path;
    if (log_dropped) note += " (" + std::to_string(log_dropped) + " bytes between them weren't kept)";
    return note;
  }

  std::string status() const {
    if (ended) return stopped ? "stopped" : "ended with exit code " + std::to_string(code);
    if (exited)
      return "the command exited with code " + std::to_string(code) +
             ", but background jobs it started still have its output open";
    return tty ? "running in a terminal" : "still running";
  }

  // Whether `diagnostics` can stand in for new output too long to show, the log holding all of it.
  bool previews(std::string_view diagnostics, size_t new_bytes) const {
    constexpr size_t kMaxPreview = 2800;
    const bool logged = log_started && !log_failed && log_size == added;
    return preview && !diagnostics.empty() && diagnostics.size() <= kMaxPreview && logged && new_bytes > 2 * kHalfResult;
  }

  // New output, if any. Call with mu held.
  std::string take(std::string_view diagnostics = {}) {
    flush_line();
    const size_t new_bytes = total - seen;
    seen = total;
    std::string output = fresh.take(ended);
    if (!previews(diagnostics, new_bytes)) return output;
    return "[Build output preview. Search the full log below, or use read_file with offset and limit.]\n" +
           std::string(diagnostics);
  }
  bool idle() const { return Clock::now() - last_output >= kQuiet; }
  bool quiet(size_t since) const { return total > since && idle(); }

  // Waits until done() (checked with mu held) or the time is up. Returns false if cancelled. Handles `calls` meanwhile,
  // without counting that time, since the user may have to approve them.
  template <class F>
  bool wait(milliseconds ms, const std::atomic<bool>* cancel, F done, CallServer* calls = nullptr,
            const CallServer::Handler& handler = {}) {
    auto end = Clock::now() + ms;
    std::unique_lock<std::mutex> lk(mu);
    // Runs the call that is waiting, and gives back the time it took.
    const auto handle_call = [&] {
      lk.unlock();
      const auto start = Clock::now();
      calls->handle_next(handler, cancel);
      end += Clock::now() - start;
      lk.lock();
    };
    while (!done()) {
      if (cancel && cancel->load()) return false;
      if (calls && calls->waiting()) {  // notify() needs mu, so one that comes after this isn't missed
        handle_call();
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
