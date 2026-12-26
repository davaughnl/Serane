#include "composer.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <system_error>
#include <utility>

#include "file_io.hpp"
#include "private_keys.hpp"
#include "rpc.hpp"
#include "tools.hpp"
#include "util.hpp"

namespace ax {

namespace {

constexpr int kBoxRows = 2;  // a status line and the draft
constexpr int kMinRows = 8, kMinCols = 30;
constexpr size_t kMaxDraft = 1 << 20;
constexpr int kEscapeMs = 50;  // how long the rest of a key's bytes can take after an Esc
constexpr int kSaveMs = 200;   // at most this often is the draft written while typing
constexpr int kPasteMs = 15;   // a paste delivers its lines at once; typed lines never arrive this fast

// For restore_terminal() and the SIGWINCH handler.
std::mutex g_mu;
bool g_changed = false;  // the terminal's settings are ours
bool g_boxed = false;    // and it has a box
termios g_saved{};
std::atomic<int> g_resize_fd{-1};

void on_resize(int) {
  const int saved = errno;
  const int fd = g_resize_fd.load();
  if (fd >= 0) (void)!write(fd, "r", 1);
  errno = saved;
}

bool window_size(int& rows, int& cols) {
  winsize ws{};
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0) return false;
  rows = ws.ws_row;
  cols = ws.ws_col;
  return rows >= kMinRows && cols >= kMinCols;
}

bool continuation_byte(char c) { return (static_cast<unsigned char>(c) & 0xC0) == 0x80; }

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

// The columns a character takes, going by its first byte: U+1100 and up take two, except for the punctuation
// and symbols in U+2000-U+2E7F.
int columns(unsigned char lead) { return lead >= 0xE3 || lead == 0xE1 ? 2 : 1; }

// The rows that a prompt's text takes, each line two columns in.
int rows_of(const std::string& s, int cols) {
  int rows = 0, width = 2;
  for (size_t i = 0; i <= s.size(); ++i) {
    if (i == s.size() || s[i] == '\n') rows += std::max(1, (width + cols - 1) / cols), width = 2;
    else if (s[i] == '\t') width += 8 - width % 8;
    else if (!continuation_byte(s[i])) width += columns(static_cast<unsigned char>(s[i]));
  }
  return rows;
}

// Lines of a draft, under where the first one started.
std::string indented(std::string_view s) {
  std::string out;
  for (char c : s) out += c == '\n' ? "\n  " : std::string(1, c);
  return out;
}

// The start or the end of `s` that fits in `width` columns, with an ellipsis for the rest. Wide characters
// take two, and some others are counted as two to be safe.
std::string fit(const std::string& s, int width, bool keep_end) {
  const auto next = [&](size_t i) {
    for (++i; i < s.size() && continuation_byte(s[i]);) ++i;
    return i;
  };
  const auto wide = [&](size_t i) { return columns(static_cast<unsigned char>(s[i])); };
  int total = 0;
  for (size_t i = 0; i < s.size(); i = next(i)) total += wide(i);
  if (total <= width) return s;
  size_t i = 0;
  if (keep_end) {
    for (; i < s.size() && total + 1 > width; i = next(i)) total -= wide(i);
    return "…" + s.substr(i);
  }
  for (int used = 1; i < s.size() && used + wide(i) <= width; i = next(i)) used += wide(i);
  return s.substr(0, i) + "…";
}

// Removes the box, keeping the output's cursor where it is.
std::string remove_box(int rows) {
  return "\x1b" "7\x1b[r\x1b[" + std::to_string(rows - kBoxRows + 1) + ";1H\x1b[0m\x1b[J\x1b" "8\x1b[?2004l\x1b[?25h";
}

std::string move_to(int row) { return "\x1b[" + std::to_string(row) + ";1H"; }

// Whether both ends are a terminal that can have a box, and we are in its foreground (in the background,
// changing it would stop us).
bool can_have_box() {
  const char* name = std::getenv("TERM");
  int rows = 0, cols = 0;
  return isatty(STDIN_FILENO) && isatty(STDOUT_FILENO) && name && *name && std::string(name) != "dumb" &&
         window_size(rows, cols) && tcgetpgrp(STDIN_FILENO) == getpgrp();
}

// Unechoed, byte-at-a-time input. The settings to go back to are kept for leave_terminal() and restore_terminal().
bool read_keys_raw(bool signals) {
  const std::lock_guard<std::mutex> g(g_mu);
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
  return true;
}

void watch_resizes(int fd) {
  g_resize_fd = fd;
  struct sigaction sa {};
  sa.sa_handler = on_resize;
  sa.sa_flags = SA_RESTART;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGWINCH, &sa, nullptr);
}

void ignore_resizes() {
  signal(SIGWINCH, SIG_DFL);
  g_resize_fd = -1;
}

}  // namespace

// ---- the draft ----

DraftEditor::Key DraftEditor::feed(char ch) {
  if (state_ != State::Text) return escaped(ch);
  if (ch == 0x1b) {
    state_ = State::Escape;
    return Key::None;
  }
  if (!pasting_) return typed(ch);
  paste(ch);
  return Key::None;
}

DraftEditor::Key DraftEditor::escaped(char ch) {
  const unsigned char c = static_cast<unsigned char>(ch);
  if (state_ == State::Escape) {
    if (c == 0x1b) return Key::None;
    state_ = c == '[' ? State::Csi : c == 'O' ? State::Ss3 : State::Text;  // anything else is Alt and a key
    params_.clear();
    return Key::None;
  }
  if (state_ == State::Ss3) {
    state_ = State::Text;
    return c == 'A' && !pasting_ ? Key::TakeBack : Key::None;
  }
  if (c >= 0x20 && c <= 0x3f) {  // a CSI parameter
    if (params_.size() < 32) params_.push_back(ch);
    return Key::None;
  }
  state_ = c == 0x1b ? State::Escape : State::Text;
  return c >= 0x40 && c <= 0x7e ? csi(ch) : Key::None;
}

DraftEditor::Key DraftEditor::csi(char last) {
  const auto is = [&](char final, const char* params) { return last == final && params_ == params; };
  if (is('~', "201")) pasting_ = false;
  if (pasting_) return Key::None;
  if (is('~', "200")) pasting_ = true;
  if (last == 'A') return Key::TakeBack;  // Up
  // Ctrl-Enter, from terminals that tell it apart from Enter.
  return is('u', "13;5") || is('~', "27;5;13") ? Key::SendNow : Key::None;
}

void DraftEditor::insert(char c) {
  if (draft.size() < kMaxDraft) draft.push_back(c);
}

// Pasted text is only ever text: a newline in it doesn't send.
void DraftEditor::paste(char ch) {
  if (ch == '\r') ch = '\n';
  const unsigned char c = static_cast<unsigned char>(ch);
  if ((c >= 0x20 && c != 0x7f) || ch == '\n' || ch == '\t') insert(ch);
}

DraftEditor::Key DraftEditor::typed(char ch) {
  const unsigned char c = static_cast<unsigned char>(ch);
  switch (c) {
    case '\r':
    case '\n': return Key::Enter;
    case 0x13: return Key::SendNow;    // Ctrl-S
    case 0x03: return Key::Interrupt;  // Ctrl-C, when it isn't a signal
    case 0x1a: return Key::Suspend;    // Ctrl-Z
    case 0x04:
      if (eof_key && draft.empty()) return Key::Eof;
      break;
    case 0x7f:
    case 0x08: erase_character(); break;
    case 0x15: draft.clear(); break;  // Ctrl-U
    case 0x17: erase_word(); break;   // Ctrl-W
    default:
      if (c >= 0x20 || c == '\t') insert(ch);
  }
  return Key::None;
}

void DraftEditor::erase_character() {
  while (!draft.empty() && continuation_byte(draft.back())) draft.pop_back();
  if (!draft.empty()) draft.pop_back();
}

void DraftEditor::erase_word() {
  const size_t end = draft.find_last_not_of(" \t\n");
  const size_t space = end == std::string::npos ? end : draft.find_last_of(" \t\n", end);
  draft.erase(space == std::string::npos ? 0 : space + 1);
}

bool DraftEditor::continue_line() {
  if (draft.empty() || draft.back() != '\\') return false;
  draft.back() = '\n';
  return true;
}

// ---- the queue ----

std::string MessageQueue::pop() {
  std::string message = std::move(messages_.front());
  messages_.pop_front();
  return message;
}

void MessageQueue::add(std::string message) {
  if (!blank(message)) messages_.push_back(std::move(message));
}

std::vector<std::string> MessageQueue::take_messages() {
  std::vector<std::string> out;
  while (!empty() && !command_first()) out.push_back(pop());
  return out;
}

std::string MessageQueue::take_next() {
  if (command_first()) return pop();
  std::string prompt;
  for (const std::string& message : take_messages()) prompt += (prompt.empty() ? "" : "\n\n") + message;
  return prompt;
}

std::string MessageQueue::with(const std::string& draft) const {
  std::string text;
  for (const std::string& message : messages_) text += (text.empty() ? "" : "\n") + message;
  if (!text.empty() && !draft.empty()) text += "\n";
  return text + draft;
}

void MessageQueue::return_to(std::string& draft) {
  draft = with(draft);
  messages_.clear();
}

// ---- the terminal ----

bool Composer::enter_terminal(bool signals) {
  if (!can_have_box()) return false;
  if (wake_[0] < 0) {
    if (!make_pipe(wake_)) return false;
    for (int fd : wake_) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
  }
  if (!read_keys_raw(signals)) return false;
  signals_ = signals;
  open_ = true;
  g_boxed = boxed_;
  watch_resizes(wake_[1]);
  rows_ = cols_ = 0;
  shown_.clear();
  if (boxed_) lay_out();
  else {
    term_.control("\x1b[?2004h");
    // Shown only now that keys are read one at a time: a Ctrl-D typed to a prompt before that is lost.
    term_.styled(ansi::bold, "›");
    term_.out(" ");
  }
  draw();
  return true;
}

void Composer::leave_terminal() {
  if (!open_) return;
  open_ = false;
  ignore_resizes();
  int rows = 0, cols = 0;
  window_size(rows, cols);
  const std::lock_guard<std::mutex> g(g_mu);
  if (!g_changed) return;
  term_.control(boxed_ ? remove_box(rows > kBoxRows ? rows : rows_) : "\x1b[?2004l");
  tcsetattr(STDIN_FILENO, TCSADRAIN, &g_saved);
  g_changed = false;
}

void restore_terminal() {
  const std::lock_guard<std::mutex> g(g_mu);
  if (!g_changed) return;
  int rows = 0, cols = 0;
  window_size(rows, cols);
  const std::string s = (g_boxed ? remove_box(rows > kBoxRows ? rows : kMinRows) : "\x1b[?2004l") + "\r\n";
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

// What the line above the draft says.
std::string Composer::status() const {
  if (!signals_) return "Enter sends · Ctrl-C clears";
  std::string text;
  if (queue_.empty()) {
    text = editor_.draft.empty() ? "type to queue a message · Ctrl-C stops" : "Enter queues · Ctrl-S sends now · Ctrl-C stops";
  } else if (send_now) {
    text = "sending " + std::to_string(queue_.size()) + " as soon as it's safe…";
  } else {
    text = std::to_string(queue_.size()) + " queued · " +
           (queue_.command_first() ? "runs when this turn ends" : "Ctrl-S sends now") + " · ↑ edits · " +
           one_line(queue_.front());
  }
  if (activity_.empty()) return text;
  return fit(one_line(activity_), std::max(10, cols_ / 2), false) + " · " + text;
}

// The draft after the "› " at the idle prompt, where the terminal's own echo would have put it.
void Composer::draw_inline() {
  std::string& draft = editor_.draft;
  int rows = 0, cols = 0;
  window_size(rows, cols);
  // Written as visible() leaves it, without out()'s "~" for the home folder: it is what was typed, and rows_of()
  // has to count the same text.
  if (draft.starts_with(shown_)) {
    term_.control(visible(indented(std::string_view(draft).substr(shown_.size()))));
  } else {
    // Only from the last line that both have: the ones above it may have scrolled out of reach.
    const size_t same = std::mismatch(shown_.begin(), shown_.end(), draft.begin(), draft.end()).first - shown_.begin();
    const size_t newline = same ? shown_.rfind('\n', same - 1) : std::string::npos;
    const size_t from = newline == std::string::npos ? 0 : newline + 1;
    const int up = cols > 0 ? rows_of(visible(shown_.substr(from)), cols) - 1 : 0;
    term_.control((up > 0 ? "\x1b[" + std::to_string(up) + "A" : "") + "\r\x1b[J");
    if (from) {
      term_.out("  ");
    } else {
      term_.styled(ansi::bold, "›");
      term_.out(" ");
    }
    term_.control(visible(indented(std::string_view(draft).substr(from))));
  }
  shown_ = draft;
}

void Composer::save() {
  if (path_.empty()) return;
  const std::string text = without_private_keys(queue_.with(editor_.draft));
  if (text == saved_) return;
  saved_at_ = std::chrono::steady_clock::now();
  std::error_code ec;
  // Written beside it and moved into place, so a crash leaves the old draft or the new one.
  const std::string tmp = path_ + "." + std::to_string(getpid());
  if (text.empty()) {
    std::filesystem::remove(path_, ec);
  } else {
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    const bool written = fd >= 0 && write_fd(fd, text);
    if (fd >= 0) ::close(fd);
    if (!written || rename(tmp.c_str(), path_.c_str()) != 0) {
      unlink(tmp.c_str());
      return;
    }
  }
  saved_ = text;
}

void Composer::keep_in(std::string path) {
  // Where it can't be shown, as with piped input, it is left for a run that can show it.
  if (!can_have_box()) return;
  const std::lock_guard<std::mutex> g(mu_);
  std::error_code ec;
  const std::filesystem::path folder = std::filesystem::path(path).parent_path();
  std::filesystem::create_directories(folder, ec);
  std::filesystem::permissions(folder, std::filesystem::perms::owner_all, ec);
  path_ = std::move(path);
  if (!try_read_text(path_, saved_) || saved_.size() > kMaxDraft) saved_.clear();
  editor_.draft = saved_;
  restored_ = !saved_.empty();
}

void Composer::draw() {
  if (open_ && !boxed_) return draw_inline();
  if (!open_ || rows_ < kMinRows || cols_ < kMinCols) return;
  const bool color = term_.color();
  std::string s = "\x1b" "7\x1b[?7l" + move_to(rows_ - 1) + "\x1b[0m\x1b[2K";
  s += (color ? ansi::dim : "") + fit(status(), cols_ - 1, false) + (color ? ansi::reset : "");
  s += move_to(rows_) + "\x1b[2K› " + fit(one_line(editor_.draft), cols_ - 4, true) + "▌";
  term_.control(s + "\x1b[?7h\x1b" "8");
}

void Composer::set_activity(const std::string& what) {
  const std::lock_guard<std::mutex> g(mu_);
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
    const std::lock_guard<std::mutex> g(mu_);
    leave_terminal();
  }
  kill(0, SIGTSTP);  // what Ctrl-Z would have done; continues here after `fg`
  const std::lock_guard<std::mutex> g(mu_);
  if (!boxed_) term_.out("\n› ");
  enter_terminal(signals);
}

// ---- reading keys ----

DraftEditor::Key Composer::pending_key() {
  const std::lock_guard<std::mutex> g(mu_);
  size_t used = 0;
  DraftEditor::Key key = DraftEditor::Key::None;
  while (used < pending_.size() && key == DraftEditor::Key::None) key = editor_.feed(pending_[used++]);
  pending_.erase(0, used);
  if (key != DraftEditor::Key::None) return key;
  if (std::chrono::steady_clock::now() - saved_at_ >= std::chrono::milliseconds(kSaveMs)) save();
  if (boxed_) lay_out();
  activity_changed_ = false;
  draw();
  return key;
}

bool Composer::drain_wake() {
  char buf[4096];
  bool stop = false;
  for (ssize_t r; (r = read(wake_[0], buf, sizeof buf)) > 0;) stop = std::find(buf, buf + r, 'q') != buf + r || stop;
  return stop;
}

DraftEditor::Key Composer::read_key() {
  using Key = DraftEditor::Key;
  for (;;) {
    if (const Key key = pending_key(); key != Key::None) return key;
    pollfd fds[3] = {{STDIN_FILENO, POLLIN, 0}, {wake_[0], POLLIN, 0}, {wait_ ? wait_->fd : -1, POLLIN, 0}};
    int timeout = editor_.in_escape() ? kEscapeMs : -1;
    {
      const std::lock_guard<std::mutex> g(mu_);
      if (!path_.empty() && timeout < 0 && without_private_keys(queue_.with(editor_.draft)) != saved_) timeout = kSaveMs;
    }
    if (wait_) {
      if (wait_->ready()) return Key::Woken;
      const long due = wait_->timeout ? wait_->timeout() : -1;
      if (wait_->ready()) return Key::Woken;  // the timeout may have made something due
      if (due >= 0 && (timeout < 0 || due < timeout)) timeout = static_cast<int>(std::min<long>(due, INT32_MAX));
    }
    const int n = poll(fds, 3, timeout);
    if (n < 0) {
      if (errno != EINTR) return Key::Eof;
      if (!signals_ && g_cancel.exchange(false)) return Key::Interrupt;
    } else if (n == 0) {
      const std::lock_guard<std::mutex> g(mu_);
      if (editor_.in_escape()) editor_.escape_timeout();
      else save();
    } else if (fds[2].revents) {
      char buf[256];
      while (poll(&fds[2], 1, 0) > 0 && read(wait_->fd, buf, sizeof buf) > 0) {
      }
    } else if (fds[1].revents) {
      if (drain_wake()) return Key::None;
    } else {
      char buf[4096];
      const ssize_t r = read(STDIN_FILENO, buf, sizeof buf);
      if (r > 0) pending_.assign(buf, static_cast<size_t>(r));
      else if (r == 0 || (errno != EINTR && errno != EAGAIN)) return Key::Eof;
    }
  }
}

void Composer::run() {
  using Key = DraftEditor::Key;
  block_sigint();
  for (;;) {
    switch (const Key key = read_key()) {
      case Key::None:
      case Key::Eof: return;
      case Key::Suspend:
        suspend();
        if (!open_) return;
        break;
      case Key::Enter:
      case Key::SendNow: {
        const std::lock_guard<std::mutex> g(mu_);
        submit(key == Key::SendNow);
        break;
      }
      case Key::TakeBack: {
        const std::lock_guard<std::mutex> g(mu_);
        take_back();
        break;
      }
      case Key::Interrupt:
      case Key::Woken: break;
    }
  }
}

void Composer::open() {
  if (thread_.joinable()) return;
  const std::lock_guard<std::mutex> g(mu_);
  restored_ = false;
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
    drain_wake();  // if it had already ended by itself
  }
  const std::lock_guard<std::mutex> g(mu_);
  leave_terminal();
  save();
}

// ---- the queue, as the rest of serane sees it ----

void Composer::submit(bool now) {
  std::string& draft = editor_.draft;
  if (!now && editor_.continue_line()) return;
  queue_.add(std::move(draft));
  draft.clear();
  if (now && !queue_.empty() && !queue_.command_first()) send_now = true;
}

void Composer::take_back() {
  send_now = false;
  queue_.return_to(editor_.draft);
}

std::vector<std::string> Composer::take() {
  const std::lock_guard<std::mutex> g(mu_);
  send_now = false;
  std::vector<std::string> out = queue_.take_messages();
  if (!out.empty()) save(), draw();
  return out;
}

bool Composer::next(std::string& out) {
  const std::lock_guard<std::mutex> g(mu_);
  send_now = false;
  out = queue_.take_next();
  if (!out.empty()) save();
  return !out.empty();
}

void Composer::stopped() {
  const std::lock_guard<std::mutex> g(mu_);
  take_back();
  save();
}

bool Composer::finish_draft(std::string& out, ReadResult& result) {
  using Key = DraftEditor::Key;
  std::string& draft = editor_.draft;
  {
    const std::lock_guard<std::mutex> g(mu_);
    const bool empty = blank(draft);
    if (restored_) return false;
    if (empty || !enter_terminal(false)) {
      if (!empty) term_.styled(ansi::yellow, "not sent: " + draft + "\n");
      draft.clear();
      return false;
    }
  }
  for (;;) {
    const Key key = read_key();
    if (key == Key::None) continue;
    if (key == Key::Suspend) {
      suspend();
      if (open_) continue;
    }
    const std::lock_guard<std::mutex> g(mu_);
    if (key == Key::TakeBack || (key == Key::Enter && editor_.continue_line())) continue;
    leave_terminal();
    if (key == Key::Enter || key == Key::SendNow) result = ReadResult::Line;
    else result = key == Key::Eof ? ReadResult::Eof : ReadResult::Interrupted;
    out = std::move(draft);
    draft.clear();
    if (result != ReadResult::Eof) save();  // at the end of input it stays for next time
    return true;
  }
}

bool Composer::prompt(std::string& out, ReadResult& result, const IdleWait* wait) {
  using Key = DraftEditor::Key;
  std::string& draft = editor_.draft;
  {
    const std::lock_guard<std::mutex> g(mu_);
    boxed_ = false;
    if (!enter_terminal(false)) {
      boxed_ = true;
      return false;
    }
    restored_ = false;
    editor_.eof_key = true;
  }
  wait_ = wait;
  out.clear();
  for (;;) {
    Key key = read_key();
    if (key == Key::Suspend) {
      suspend();
      if (open_) continue;
      key = Key::Eof;
    }
    const std::lock_guard<std::mutex> g(mu_);
    if (key == Key::None || key == Key::TakeBack) continue;
    if (key == Key::Enter) {
      pollfd more{STDIN_FILENO, POLLIN, 0};
      if (!pending_.empty() || poll(&more, 1, kPasteMs) > 0) {  // more of a paste
        draft += '\n';
        continue;
      }
      if (editor_.continue_line()) {
        draw();
        continue;
      }
    }
    draw();
    leave_terminal();
    wait_ = nullptr;
    boxed_ = true;
    editor_.eof_key = false;
    if (key == Key::Enter || key == Key::SendNow) {
      result = ReadResult::Line;
      out = std::move(draft);
      draft.clear();
      term_.out("\n");
    } else if (key == Key::Interrupt) {
      result = ReadResult::Interrupted;
      draft.clear();
    } else {
      result = key == Key::Woken ? ReadResult::Woken : ReadResult::Eof;
    }
    term_.mark_line_start();
    save();
    return true;
  }
}

}  // namespace ax
