#include "composer.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>

#include "rpc.hpp"
#include "tools.hpp"

namespace ax {

namespace {

constexpr int kBoxRows = 2;  // a status line and the draft
constexpr int kMinRows = 8, kMinCols = 30;
constexpr size_t kMaxDraft = 1 << 20;
constexpr int kEscapeMs = 50;  // how long the rest of a key's bytes can take after an Esc

// For restore_terminal() and the SIGWINCH handler.
std::mutex g_mu;
bool g_changed = false;  // the terminal has a box
termios g_saved{};
std::atomic<int> g_resize_fd{-1};

void on_resize(int) {
  const int saved = errno;
  const int fd = g_resize_fd.load();
  if (fd >= 0) (void)!write(fd, "r", 1);
  errno = saved;
}

bool blank(const std::string& s) { return s.find_first_not_of(" \t\r\n") == std::string::npos; }

bool window_size(int& rows, int& cols) {
  winsize ws{};
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0) return false;
  rows = ws.ws_row;
  cols = ws.ws_col;
  return rows >= kMinRows && cols >= kMinCols;
}

// `s` on one line, with nothing in it that the terminal would act on.
std::string one_line(const std::string& s) {
  std::string out;
  for (char c : visible(s)) {
    if (c == '\n') out += "⏎";
    else if (c == '\t') out += ' ';
    else if (c != '\r') out += c;
  }
  return out;
}

// The start or the end of `s` that fits in `width` columns. Wide characters take two, and
// some others are counted as two to be safe.
std::string fit(const std::string& s, int width, bool keep_end) {
  std::vector<std::string> chars;
  std::vector<int> widths;
  int total = 0;
  for (size_t i = 0; i < s.size();) {
    size_t n = 1;
    while (i + n < s.size() && (static_cast<unsigned char>(s[i + n]) & 0xC0) == 0x80) ++n;
    chars.push_back(s.substr(i, n));
    const unsigned char lead = static_cast<unsigned char>(s[i]);
    // U+1100 and up, except for the punctuation and symbols in U+2000-U+2E7F.
    widths.push_back(lead >= 0xE3 || lead == 0xE1 ? 2 : 1);
    total += widths.back();
    i += n;
  }
  if (total <= width) return s;
  std::string out;
  int used = 1;  // for the ellipsis
  if (keep_end) {
    size_t i = chars.size();
    while (i > 0 && used + widths[i - 1] <= width) used += widths[--i];
    out = "…";
    for (; i < chars.size(); ++i) out += chars[i];
  } else {
    for (size_t i = 0; i < chars.size() && used + widths[i] <= width; ++i) {
      out += chars[i];
      used += widths[i];
    }
    out += "…";
  }
  return out;
}

// Removes the box, keeping the output's cursor where it is.
std::string remove_box(int rows) {
  return "\x1b" "7\x1b[r\x1b[" + std::to_string(rows - kBoxRows + 1) + ";1H\x1b[0m\x1b[J\x1b" "8\x1b[?2004l\x1b[?25h";
}

}  // namespace

// --- DraftEditor

DraftEditor::Key DraftEditor::feed(char ch) {
  const unsigned char c = static_cast<unsigned char>(ch);
  switch (state_) {
    case State::Escape:
      if (c == 0x1b) return Key::None;
      state_ = c == '[' ? State::Csi : c == 'O' ? State::Ss3 : State::Text;  // anything else is Alt and a key
      params_.clear();
      return Key::None;
    case State::Csi:
      if (c >= 0x20 && c <= 0x3f) {
        if (params_.size() < 32) params_.push_back(ch);
        return Key::None;
      }
      state_ = c == 0x1b ? State::Escape : State::Text;
      return c >= 0x40 && c <= 0x7e ? csi(ch) : Key::None;
    case State::Ss3:
      state_ = State::Text;
      return c == 'A' && !pasting_ ? Key::TakeBack : Key::None;
    case State::Text:
      break;
  }
  if (c == 0x1b) {
    state_ = State::Escape;
    return Key::None;
  }
  if (pasting_) {
    if (c == '\r') ch = '\n';
    if ((c >= 0x20 && c != 0x7f) || ch == '\n' || ch == '\t') {
      if (draft.size() < kMaxDraft) draft.push_back(ch);
    }
    return Key::None;
  }
  switch (c) {
    case '\r':
    case '\n': return Key::Enter;
    case 0x13: return Key::SendNow;    // Ctrl-S
    case 0x03: return Key::Interrupt;  // Ctrl-C, when it isn't a signal
    case 0x1a: return Key::Suspend;    // Ctrl-Z
    case 0x7f:
    case 0x08:
      while (!draft.empty() && (static_cast<unsigned char>(draft.back()) & 0xC0) == 0x80) draft.pop_back();
      if (!draft.empty()) draft.pop_back();
      return Key::None;
    case 0x15: draft.clear(); return Key::None;  // Ctrl-U
    case 0x17: {                                 // Ctrl-W
      const size_t end = draft.find_last_not_of(" \t\n");
      const size_t space = end == std::string::npos ? end : draft.find_last_of(" \t\n", end);
      draft.erase(space == std::string::npos ? 0 : space + 1);
      return Key::None;
    }
    default: break;
  }
  if ((c >= 0x20 || c == '\t') && draft.size() < kMaxDraft) draft.push_back(ch);
  return Key::None;
}

DraftEditor::Key DraftEditor::csi(char last) {
  if (last == '~' && params_ == "201") pasting_ = false;
  if (pasting_) return Key::None;
  if (last == '~' && params_ == "200") pasting_ = true;
  if (last == 'A') return Key::TakeBack;  // Up
  // Ctrl-Enter, from terminals that tell it apart from Enter.
  if ((last == 'u' && params_ == "13;5") || (last == '~' && params_ == "27;5;13")) return Key::SendNow;
  return Key::None;
}

void DraftEditor::escape_timeout() { state_ = State::Text; }

// --- Composer: the terminal

bool Composer::enter_terminal(bool signals) {
  const char* name = std::getenv("TERM");
  int rows = 0, cols = 0;
  if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) || !name || !*name || std::string(name) == "dumb" ||
      !window_size(rows, cols) || tcgetpgrp(STDIN_FILENO) != getpgrp())  // in the background, changing it would stop us
    return false;
  if (wake_[0] < 0) {
    if (!make_pipe(wake_)) return false;
    for (int fd : wake_) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
  }
  {
    std::lock_guard<std::mutex> g(g_mu);
    if (tcgetattr(STDIN_FILENO, &g_saved) != 0) return false;
    termios t = g_saved;
    t.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | IEXTEN);
    if (!signals) t.c_lflag &= ~static_cast<tcflag_t>(ISIG);
    t.c_iflag &= ~static_cast<tcflag_t>(IXON);  // so Ctrl-S reaches us
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    // These would leave the terminal as it is now. Ctrl-Z is read as a key instead.
    t.c_cc[VSUSP] = t.c_cc[VQUIT] = _POSIX_VDISABLE;
    if (tcsetattr(STDIN_FILENO, TCSADRAIN, &t) != 0) return false;
    g_changed = true;
  }
  signals_ = signals;
  open_ = true;
  g_resize_fd = wake_[1];
  struct sigaction sa {};
  sa.sa_handler = on_resize;
  sa.sa_flags = SA_RESTART;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGWINCH, &sa, nullptr);
  rows_ = cols_ = 0;
  lay_out();
  draw();
  return true;
}

void Composer::leave_terminal() {
  if (!open_) return;
  open_ = false;
  signal(SIGWINCH, SIG_DFL);
  g_resize_fd = -1;
  int rows = 0, cols = 0;
  window_size(rows, cols);
  std::lock_guard<std::mutex> g(g_mu);
  if (!g_changed) return;
  term_.control(remove_box(rows > kBoxRows ? rows : rows_));
  tcsetattr(STDIN_FILENO, TCSADRAIN, &g_saved);
  g_changed = false;
}

void restore_terminal() {
  std::lock_guard<std::mutex> g(g_mu);
  if (!g_changed) return;
  int rows = 0, cols = 0;
  window_size(rows, cols);
  const std::string s = remove_box(rows > kBoxRows ? rows : kMinRows) + "\r\n";
  (void)!write(STDOUT_FILENO, s.data(), s.size());
  tcsetattr(STDIN_FILENO, TCSANOW, &g_saved);
  g_changed = false;
}

// Keeps output to the rows above the box, after making room below the cursor.
void Composer::lay_out() {
  int rows = 0, cols = 0;
  const bool fits = window_size(rows, cols);
  if (!open_ || (rows == rows_ && cols == cols_)) return;
  rows_ = rows;
  cols_ = cols;
  // Set the region only after the cursor has moved above the box, and put the cursor back each
  // time, because changing the region moves it. "\x1bD" moves down, scrolling if it has to, and
  // unlike a newline it stays in the same column.
  std::string s = "\x1b" "7\x1b[r\x1b" "8\x1b[J";
  if (fits) {
    for (int i = 0; i < kBoxRows; ++i) s += "\x1b" "D";
    s += "\x1b[" + std::to_string(kBoxRows) + "A\x1b" "7\x1b[1;" + std::to_string(rows_ - kBoxRows) + "r\x1b" "8";
  }
  term_.control(s + "\x1b[?25l\x1b[?2004h");
}

void Composer::draw() {
  if (!open_ || rows_ < kMinRows || cols_ < kMinCols) return;
  std::string status;
  if (!signals_) {
    status = "Enter sends · Ctrl-C clears";
  } else if (queue_.empty()) {
    status = editor_.draft.empty() ? "type to queue a message · Ctrl-C stops" : "Enter queues · Ctrl-S sends now · Ctrl-C stops";
  } else if (send_now) {
    status = "sending " + std::to_string(queue_.size()) + " as soon as it's safe…";
  } else {
    const bool command = is_command_(queue_.front());
    status = std::to_string(queue_.size()) + " queued · " + (command ? "runs when this turn ends" : "Ctrl-S sends now") +
             " · ↑ edits · " + one_line(queue_.front());
  }
  if (signals_ && !activity_.empty()) status = fit(one_line(activity_), std::max(10, cols_ / 2), false) + " · " + status;
  const bool color = term_.color();
  std::string s = "\x1b" "7\x1b[?7l\x1b[" + std::to_string(rows_ - 1) + ";1H\x1b[0m\x1b[2K";
  s += (color ? ansi::dim : "") + fit(status, cols_ - 1, false) + (color ? ansi::reset : "");
  s += "\x1b[" + std::to_string(rows_) + ";1H\x1b[2K› " + fit(one_line(editor_.draft), cols_ - 4, true) + "▌";
  term_.control(s + "\x1b[?7h\x1b" "8");
}

void Composer::set_activity(const std::string& what) {
  std::lock_guard<std::mutex> g(mu_);
  if (activity_ == what) return;
  const bool same_wake = activity_changed_;
  activity_ = what;
  activity_changed_ = true;
  // The box's thread draws it, once for all that has changed since: a command can print faster than that.
  if (open_ && !same_wake) (void)!write(wake_[1], "a", 1);
}

void Composer::suspend() {
  const bool signals = signals_;
  {
    std::lock_guard<std::mutex> g(mu_);
    leave_terminal();
  }
  kill(0, SIGTSTP);  // what Ctrl-Z would have done; continues here after `fg`
  std::lock_guard<std::mutex> g(mu_);
  enter_terminal(signals);
}

// --- Composer: input

DraftEditor::Key Composer::read_key(int wake_fd) {
  using Key = DraftEditor::Key;
  for (;;) {
    {
      std::lock_guard<std::mutex> g(mu_);
      size_t used = 0;
      Key key = Key::None;
      while (used < pending_.size() && key == Key::None) key = editor_.feed(pending_[used++]);
      pending_.erase(0, used);
      if (key != Key::None) return key;
      lay_out();
      activity_changed_ = false;
      draw();
    }
    pollfd fds[2] = {{STDIN_FILENO, POLLIN, 0}, {wake_fd, POLLIN, 0}};
    const int n = poll(fds, 2, editor_.in_escape() ? kEscapeMs : -1);
    if (n < 0) {
      if (errno != EINTR) return Key::Eof;
      if (!signals_ && g_cancel.exchange(false)) return Key::Interrupt;
      continue;
    }
    if (n == 0) {
      std::lock_guard<std::mutex> g(mu_);
      editor_.escape_timeout();
      continue;
    }
    char buf[4096];
    if (fds[1].revents) {
      bool stop = false;
      for (ssize_t r; (r = read(wake_fd, buf, sizeof buf)) > 0;)
        for (ssize_t i = 0; i < r; ++i) stop = stop || buf[i] == 'q';
      if (stop) return Key::None;
      continue;
    }
    const ssize_t r = read(STDIN_FILENO, buf, sizeof buf);
    if (r > 0) pending_.assign(buf, static_cast<size_t>(r));
    else if (r == 0 || (errno != EINTR && errno != EAGAIN)) return Key::Eof;
  }
}

void Composer::run() {
  using Key = DraftEditor::Key;
  block_sigint();
  for (;;) {
    const Key key = read_key(wake_[0]);
    if (key == Key::None || key == Key::Eof) return;
    if (key == Key::Suspend) {
      suspend();
      if (!open_) return;
      continue;
    }
    std::lock_guard<std::mutex> g(mu_);
    if (key == Key::Enter) submit(false);
    else if (key == Key::SendNow) submit(true);
    else if (key == Key::TakeBack) take_back();
  }
}

void Composer::open() {
  if (thread_.joinable()) return;
  std::lock_guard<std::mutex> g(mu_);
  if (!enter_terminal(true)) return;
  try {
    thread_ = std::thread([this] { run(); });
  } catch (const std::system_error&) {
    leave_terminal();
  }
}

void Composer::close() {
  if (thread_.joinable()) {
    (void)!write(wake_[1], "q", 1);
    thread_.join();
    char buf[64];
    while (read(wake_[0], buf, sizeof buf) > 0) {}  // if it had already ended by itself
  }
  std::lock_guard<std::mutex> g(mu_);
  leave_terminal();
}

void Composer::submit(bool now) {
  std::string& draft = editor_.draft;
  if (!now && !draft.empty() && draft.back() == '\\') {
    draft.back() = '\n';
    return;
  }
  if (!blank(draft)) queue_.push_back(std::move(draft));
  draft.clear();
  if (now && !queue_.empty() && !is_command_(queue_.front())) send_now = true;
}

void Composer::take_back() {
  send_now = false;
  std::string text;
  for (const auto& m : queue_) text += (text.empty() ? "" : "\n") + m;
  queue_.clear();
  if (!text.empty() && !editor_.draft.empty()) text += "\n";
  editor_.draft.insert(0, text);
}

std::vector<std::string> Composer::take() {
  std::lock_guard<std::mutex> g(mu_);
  send_now = false;
  std::vector<std::string> out;
  while (!queue_.empty() && !is_command_(queue_.front())) {
    out.push_back(std::move(queue_.front()));
    queue_.pop_front();
  }
  if (!out.empty()) draw();
  return out;
}

bool Composer::next(std::string& out) {
  std::lock_guard<std::mutex> g(mu_);
  send_now = false;
  out.clear();
  while (!queue_.empty()) {
    const bool command = is_command_(queue_.front());
    if (command && !out.empty()) break;
    out += (out.empty() ? "" : "\n\n") + queue_.front();
    queue_.pop_front();
    if (command) break;
  }
  return !out.empty();
}

void Composer::stopped() {
  std::lock_guard<std::mutex> g(mu_);
  take_back();
}

bool Composer::finish_draft(std::string& out, ReadResult& result) {
  using Key = DraftEditor::Key;
  {
    std::lock_guard<std::mutex> g(mu_);
    if (blank(editor_.draft)) {
      editor_.draft.clear();
      return false;
    }
    if (!enter_terminal(false)) {
      term_.styled(ansi::yellow, "not sent: " + editor_.draft + "\n");
      editor_.draft.clear();
      return false;
    }
  }
  for (;;) {
    const Key key = read_key(wake_[0]);
    if (key == Key::None) continue;
    if (key == Key::Suspend) {
      suspend();
      if (open_) continue;
    }
    std::lock_guard<std::mutex> g(mu_);
    std::string& draft = editor_.draft;
    if (key == Key::Enter && !draft.empty() && draft.back() == '\\') {
      draft.back() = '\n';
      continue;
    }
    if (key == Key::TakeBack) continue;
    leave_terminal();
    result = key == Key::Enter || key == Key::SendNow ? ReadResult::Line
             : key == Key::Eof                        ? ReadResult::Eof
                                                      : ReadResult::Interrupted;
    out = std::move(draft);
    draft.clear();
    return true;
  }
}

}  // namespace ax
