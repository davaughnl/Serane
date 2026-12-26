#include "term_ui.hpp"

#include "choices.hpp"

#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include "composer.hpp"
#include "display_path.hpp"
#include "session_status.hpp"
#include "notify.hpp"
#include "turn_summary.hpp"

namespace ax {

namespace {

// Empties the pipe that signalled there may be something to do, so poll doesn't spin on it.
void drain(int fd) {
  char buf[64];
  while (::read(fd, buf, sizeof buf) > 0) {}
}

// Ctrl-C arrived while waiting for input: true once per press.
bool interrupted() { return errno == EINTR && g_cancel.exchange(false); }

// Waits for stdin, or for wait->ready(). Returns Line when stdin can be read.
ReadResult wait_idle(const IdleWait& wait) {
  pollfd fds[2] = {{STDIN_FILENO, POLLIN, 0}, {wait.fd, POLLIN, 0}};
  pollfd& typed = fds[0];
  pollfd& woken = fds[1];
  while (!wait.ready()) {
    const long due = wait.timeout ? wait.timeout() : -1;
    if (wait.ready()) break;  // the timeout may have made something due
    typed.revents = woken.revents = 0;
    const int n = poll(fds, 2, due > INT32_MAX ? -1 : static_cast<int>(due));
    if (n < 0 && errno == EINTR) {
      if (interrupted()) return ReadResult::Interrupted;
      continue;
    }
    if (woken.revents & POLLIN) drain(wait.fd);
    if (n > 0 && typed.revents) return ReadResult::Line;
  }
  return ReadResult::Woken;
}

// Appends stdin up to the next newline, a byte at a time so nothing past it is taken.
ReadResult take_line(std::string& line) {
  for (;;) {
    char c;
    const ssize_t n = ::read(STDIN_FILENO, &c, 1);
    if (n == 1 && c == '\n') return ReadResult::Line;
    if (n == 1) {
      line.push_back(c);
      continue;
    }
    if (n == 0) return line.empty() ? ReadResult::Eof : ReadResult::Line;
    if (errno != EINTR) return ReadResult::Eof;
    if (!interrupted()) continue;
    line.clear();
    return ReadResult::Interrupted;
  }
}

// Whether the prompt goes on after `line`: it ends in a backslash, which is taken off, or more was pasted with it.
bool goes_on(std::string& line, Term& term) {
  if (line.ends_with('\\')) {
    line.pop_back();
    term.out("  ");
    return true;
  }
  if (!isatty(STDIN_FILENO)) return false;
  // A paste delivers its lines at once; typed lines never arrive this fast.
  pollfd p{STDIN_FILENO, POLLIN, 0};
  return poll(&p, 1, 15) > 0 && (p.revents & POLLIN);
}

}  // namespace

ReadResult read_line(std::string& line, const IdleWait* wait) {
  line.clear();
  // The terminal is line-buffered: until Enter, typing isn't readable, so a wake can come in while the user
  // types. What they typed stays in the terminal's buffer, and the message box picks it up.
  if (wait && wait->fd >= 0)
    if (const ReadResult idle = wait_idle(*wait); idle != ReadResult::Line) return idle;
  return take_line(line);
}

bool can_ask_user() { return isatty(STDIN_FILENO); }

void discard_pending_input() {
  if (isatty(STDIN_FILENO)) tcflush(STDIN_FILENO, TCIFLUSH);
}

ReadResult read_prompt(std::string& input, Term& term, const IdleWait* wait) {
  input.clear();
  std::string line;
  ReadResult r = read_line(line, wait);
  if (r == ReadResult::Woken) return r;
  while (r == ReadResult::Line) {
    const bool more = goes_on(line, term);
    input += line;
    if (!more) break;
    input += "\n";
    r = read_line(line);
  }
  term.mark_line_start();
  if (r == ReadResult::Interrupted) return r;
  return r == ReadResult::Line || !input.empty() ? ReadResult::Line : ReadResult::Eof;
}

bool ask_yes(Term& term, const char* style, const std::string& question) {
  discard_pending_input();
  term.styled(style, question);
  std::string answer;
  const ReadResult read = read_line(answer);
  term.mark_line_start();
  return read == ReadResult::Line && (answer == "y" || answer == "Y" || answer == "yes");
}

std::string fmt_tokens(int64_t n) {
  char buf[32];
  if (n < 1000) std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(n));
  else if (n < 1000000) std::snprintf(buf, sizeof buf, "%.1fk", n / 1e3);
  else std::snprintf(buf, sizeof buf, "%.1fM", n / 1e6);
  return buf;
}

void Term::out(std::string_view s) {
  if (s.empty()) return;
  std::lock_guard<std::recursive_mutex> g(mu_);
  const std::string safe = tilde_home(visible(s));
  last_ = safe.back();
  std::fwrite(safe.data(), 1, safe.size(), stdout);
  std::fflush(stdout);
  for (const char ch : safe) {
    if (ch == '\n' || ch == '\r') col_ = 0;
    else if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) ++col_;
  }
  word_.clear();
  word_cols_ = 0;
}

namespace {
int terminal_columns() {
  winsize ws{};
  return ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 ? ws.ws_col : 0;
}

TermMarkdown markdown_on(Term& term) {
  return TermMarkdown([&term](const std::string& style, std::string_view text) {
    if (style == ansi::code_block) term.styled(ansi::cyan, text);
    else term.flow(style.c_str(), text);
  }, terminal_columns() - 1);
}

// Prints one line of a diff, coloured by what happened to it.
void diff_line(Term& term, const DiffLine& line) {
  switch (line.kind) {
    case '-': return term.styled(ansi::red, "    - " + line.text + "\n");
    case '+': return term.styled(ansi::green, "    + " + line.text + "\n");
    case '~': return term.styled(ansi::bold, "    " + line.text + "\n");
    default: term.out("      " + line.text + "\n");
  }
}

// A line under a tool call, cut to what fits.
std::string preview_line(std::string_view line, bool first) {
  constexpr size_t kWidth = 160;  // bytes of a line that are shown
  std::string out = first ? "  ⎿ " : "    ";
  out += line.substr(0, kWidth);
  out += line.size() > kWidth ? "…\n" : "\n";
  return out;
}

// Takes the first line off `text`.
std::string_view next_line(std::string_view& text) {
  const size_t end = text.find('\n');
  const std::string_view line = text.substr(0, end);
  text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
  return line;
}
}  // namespace

void Term::reply(std::string_view s) {
  std::lock_guard<std::recursive_mutex> g(mu_);
  if (!color_) return out(s);
  TermMarkdown md = markdown_on(*this);
  md.feed(s);
  md.finish();
}

void Term::diff(const std::vector<DiffLine>& lines) {
  std::lock_guard<std::recursive_mutex> g(mu_);
  ensure_newline();
  for (const DiffLine& line : lines) diff_line(*this, line);
}

void Term::style(const char* code) {
  std::lock_guard<std::recursive_mutex> g(mu_);
  if (!color_) return;
  std::fputs(code, stdout);
}

void Term::control(const std::string& codes) {
  std::lock_guard<std::recursive_mutex> g(mu_);
  std::fwrite(codes.data(), 1, codes.size(), stdout);
  std::fflush(stdout);
}

void Term::prompt(const std::string& text) {
  std::lock_guard<std::recursive_mutex> g(mu_);
  ensure_newline();
  styled(ansi::bold, "›");
  out(" " + text + "\n");
}

void Term::ensure_newline() {
  std::lock_guard<std::recursive_mutex> g(mu_);
  if (last_ != '\n') out("\n");
}

void Term::flow(const char* style_code, std::string_view s) {
  std::lock_guard<std::recursive_mutex> g(mu_);
  const int columns = color_ ? terminal_columns() : 0;
  if (columns < 20 || s.empty()) return styled(style_code, s);
  const size_t width = static_cast<size_t>(columns - 1);  // never the last column, where the cursor can't step back
  const std::string safe = tilde_home(visible(s));
  std::string send = style_code;
  if (!word_.empty()) word_ += style_code;
  const auto new_word = [&] { word_.clear(), word_cols_ = 0; };
  for (size_t i = 0, next = 0; i < safe.size(); i = next) {
    for (next = i + 1; next < safe.size() && (static_cast<unsigned char>(safe[next]) & 0xC0) == 0x80;) ++next;
    const std::string_view ch = std::string_view(safe).substr(i, next - i);
    const size_t wide = static_cast<unsigned char>(ch[0]) >= 0xE3 ? 2 : 1;  // CJK and emoji
    // A wrapped line starts under its own text, past the indent and any bullet.
    if (col_ == 0) indent_ = 0;
    if (col_ == indent_ && (ch == " " || ch == "•")) indent_ += ch == " " ? 1 : 2;
    const std::string margin(indent_ < width / 2 ? indent_ : 0, ' ');
    if (ch == "\n") {
      send += ch, col_ = 0, new_word();
    } else if (ch == " ") {
      if (col_ + 1 > width) send += "\n" + margin, col_ = margin.size();
      else send += ch, ++col_;
      new_word();
    } else {
      if (col_ + wide > width) {
        // Take the word back and start it on the next line, unless it is a whole line long by itself.
        if (word_cols_ && word_cols_ + margin.size() < col_ && margin.size() + word_cols_ + wide <= width) {
          send += std::string(word_cols_, '\b') + "\x1b[K\n" + margin + word_ + style_code;
          col_ = margin.size() + word_cols_;
        } else {
          send += "\n" + margin, col_ = margin.size(), new_word();
        }
      }
      if (word_.empty()) word_ = style_code;
      send += ch;
      word_ += ch;
      col_ += wide;
      word_cols_ += wide == 1 ? 1 : width;  // a word with wide characters is left where it is
    }
  }
  last_ = safe.back();
  if (*style_code) send += ansi::reset;
  std::fwrite(send.data(), 1, send.size(), stdout);
  std::fflush(stdout);
}

void Term::styled(const char* code, std::string_view s) {
  std::lock_guard<std::recursive_mutex> g(mu_);
  style(code);
  out(s);
  style(ansi::reset);
}

void Term::preview(const std::string& text, bool error, int max_lines) {
  std::lock_guard<std::recursive_mutex> g(mu_);
  ensure_newline();
  style(error ? ansi::red : ansi::dim);
  std::string_view rest = text;
  for (int shown = 0; !rest.empty() && shown < max_lines; ++shown) {
    const std::string line = preview_line(next_line(rest), shown == 0);
    if (error) flow(ansi::red, line);  // a message, to be read; other output is left as it came
    else out(line);
  }
  if (!rest.empty()) out("    …\n");
  style(ansi::reset);
}

TerminalFrontend::TerminalFrontend(Term& term, bool show_thinking)
    : markdown_(markdown_on(term)), t_(term), show_thinking_(show_thinking) {}

void TerminalFrontend::notify(const std::string& what) {
  if (!composer_) return;  // a single prompt: whoever runs it is waiting for it, or isn't a person
  if (std::chrono::steady_clock::now() - asked_ < std::chrono::duration<double>(kAwaySeconds)) return;
  t_.control(notification(what));
}

void TerminalFrontend::tool_writing(const Writing& progress) {
  if (composer_) composer_->set_activity(describe(progress));
}

void TerminalFrontend::tool_output(const std::string&, std::string_view text) {
  if (!composer_) return;
  // The box has one line: the last one that says something.
  const size_t end = text.find_last_not_of(" \t\r\n");
  if (end == std::string_view::npos) return;
  const size_t start = text.find_last_of('\n', end) + 1;  // 0 when there is only one line
  composer_->set_activity(std::string(text.substr(start, std::min<size_t>(end + 1 - start, 400))));
}

void TerminalFrontend::block_start(const std::string& type) {
  if (status_) status_->saved();  // a new conversation has been saved by now
  if (composer_) composer_->set_activity("");
  if (type == "compaction") {
    t_.ensure_newline();
    t_.styled(ansi::dim, "[compacting context…]\n");
  } else if (type == "text") {
    t_.ensure_newline();
    markdown_.set_width(terminal_columns() - 1);
  } else if (type == "thinking" && show_thinking_) {
    t_.ensure_newline();
    t_.style(ansi::dim);
    t_.style(ansi::italic);  // told apart from the reply where faint looks like plain text
    in_thinking_ = thinking_newline_ = true;
    thinking_shown_ = 0;
    thinking_tail_.clear();
  }
}

void TerminalFrontend::text_delta(std::string_view text) {
  if (t_.color()) markdown_.feed(text);
  else t_.out(text);
}

void TerminalFrontend::thinking_delta(std::string_view text) {
  if (!show_thinking_) return;
  // A glimpse of it: about three lines, without the blank line many models put after every sentence.
  const size_t line = static_cast<size_t>(std::max(terminal_columns(), 40)), budget = 3 * line;
  for (size_t i = 0, next = 0; i < text.size() && thinking_shown_ <= budget; i = next) {
    next = std::min(text.find(' ', i), text.find('\n', i));
    next = next == text.npos ? text.size() : next + 1;
    const std::string_view piece = text.substr(i, next - i);
    if (piece == "\n" && thinking_newline_) continue;
    thinking_newline_ = piece.back() == '\n';
    thinking_shown_ += piece.size() + (thinking_newline_ ? line / 2 : 0);  // a short line uses a line too
    if (thinking_shown_ > budget) t_.out("…");
    else t_.flow("", piece);
  }
  // Past that, the end of it stays in sight above the message box, so a long think doesn't look like a hang.
  if (!composer_ || thinking_shown_ <= budget) return;
  thinking_tail_ += text;
  if (thinking_tail_.size() > 400) thinking_tail_.erase(0, thinking_tail_.size() - 400);
  while (!thinking_tail_.empty() && (static_cast<unsigned char>(thinking_tail_.front()) & 0xC0) == 0x80) thinking_tail_.erase(0, 1);
  const size_t end = thinking_tail_.find_last_not_of('\n');
  if (end == std::string::npos) return;
  const size_t start = thinking_tail_.find_last_of('\n', end) + 1;
  composer_->set_activity(thinking_tail_.substr(start, end + 1 - start));
}

void TerminalFrontend::block_stop(const json::Value& b) {
  const std::string& type = b["type"].as_str();
  if (type == "compaction") {
    t_.styled(ansi::dim, b["content"].is_null() ? "[compaction skipped]\n" : "[context compacted]\n");
  } else if (type == "thinking" && in_thinking_) {
    end_thinking();
    t_.ensure_newline();
  } else if (type == "text") {
    markdown_.finish();
    t_.ensure_newline();
  }
}

void TerminalFrontend::reply_discarded() {
  end_thinking();
  markdown_.finish();
  t_.ensure_newline();
  t_.styled(ansi::yellow, "[the reply was cut off; ignore it, serane is asking again]\n");
}

void TerminalFrontend::tool_start(const std::string&, const std::string& name, const json::Value& input) {
  if (composer_) composer_->set_activity("");
  markdown_.finish();
  t_.ensure_newline();
  t_.styled(ansi::cyan, "● ");
  t_.styled(ansi::bold, name);
  t_.out(" " + tool_summary(name, input) + "\n");
  if (status_) status_->tool_started(name, input);
}

void TerminalFrontend::task_start(const std::string& id, const std::string& title) {
  if (status_) status_->task_started(id, title);
}

void TerminalFrontend::task_end(const std::string& id) {
  if (status_) status_->task_ended(id);
}

namespace {

// Closes the message box for as long as this exists, so that what is typed into it can't answer a question.
struct ComposerClosed {
  Composer* composer;
  explicit ComposerClosed(Composer* c) : composer(c) {
    if (composer) composer->close();
  }
  ~ComposerClosed() {
    if (composer) composer->open();
  }
};

// The question whether to allow a call. `scope` is what "don't ask again" would cover, or "".
Choices approval_choices(const std::string& name, const std::string& scope) {
  Choices choices{"  allow " + name + "?"};
  choices.items.push_back({"Yes", "", "y", 'y'});
  if (!scope.empty()) choices.items.push_back({"Yes, and don't ask again", "for " + scope, "a", 'a', false, true});
  choices.items.push_back({"No", "", "n", 'n'});
  choices.typed = static_cast<long>(choices.items.size());
  choices.items.push_back({"No, and tell serane what to do instead", "", "tell", 0});
  choices.typed_prompt = "or type what to do instead: ";
  return choices;
}

// What the answer to that question means. Ctrl-C at it also cancels the turn.
Frontend::Approval decision(const Picked& pick, std::string& feedback) {
  if (pick.command == "y") return Frontend::Approval::Allow;
  if (pick.command == "a") return Frontend::Approval::AllowAlways;
  if (pick.interrupted) g_cancel.store(true);
  if (pick.command == "tell") feedback = pick.text;
  return Frontend::Approval::Deny;  // no, esc or ctrl-c
}

}  // namespace

Frontend::Approval TerminalFrontend::approve(const std::string&, const std::string& name, const json::Value& input,
                                             const std::string& about, std::string& feedback) {
  feedback.clear();
  const auto explain = [&] {
    if (!about.empty()) t_.styled(ansi::dim, "  " + visible(about) + "\n");
  };
  if (!can_ask_user()) {
    explain();
    t_.styled(ansi::yellow, "  denied: approval needs a terminal (stdin is not a TTY); pass -y to allow tools\n");
    return Approval::Deny;
  }
  const SessionStatus::Asking asking(status_, name, input, about);
  const ComposerClosed closed(composer_);
  const std::string scope = always_label(name, input, "");
  explain();
  t_.diff(approval_details(name, input, ""));
  notify("Serane needs your approval");
  discard_pending_input();
  const Picked pick = pick_in_terminal(t_, approval_choices(name, scope));
  turn_started();
  return decision(pick, feedback);
}

void TerminalFrontend::tool_end(const std::string&, const std::string&, const json::Value&, const ToolResult& r) {
  if (composer_) composer_->set_activity("");
  t_.preview(r.text, r.is_error);
}

void TerminalFrontend::notice(Level level, const std::string& message) {
  t_.ensure_newline();
  const char* c = level == Level::Error ? ansi::red : level == Level::Warn ? ansi::yellow : ansi::dim;
  t_.flow(c, (level == Level::Error ? "error: " : "") + message + "\n");
}

void TerminalFrontend::end_thinking() {
  if (!in_thinking_) return;
  t_.style(ansi::reset);
  in_thinking_ = false;
}

std::vector<std::string> TerminalFrontend::take_messages() {
  if (!composer_) return {};
  std::vector<std::string> out = composer_->take();
  if (!out.empty()) end_thinking(), markdown_.finish(), turn_started();
  for (const auto& m : out) t_.prompt(m);
  return out;
}

void TerminalFrontend::files_changed(size_t files) {
  t_.styled(ansi::dim, "  " + std::to_string(files) + (files == 1 ? " file" : " files") + " changed · " +
                           (composer_ ? "/undo" : "serane undo") + " puts " + (files == 1 ? "it" : "them") + " back\n");
}

const std::atomic<bool>* TerminalFrontend::send_now() const { return composer_ ? &composer_->send_now : nullptr; }

namespace {

// Why a turn ended early, or null if it ran to its end.
const char* stop_message(const std::string& reason) {
  static constexpr std::pair<const char*, const char*> kStops[] = {
      {"cancelled", "[interrupted]\n"},
      {"max_tokens", "[response hit max_tokens]\n"},
      {"model_context_window_exceeded", "[response cut off: the context window is full]\n"},
  };
  for (const auto& [name, message] : kStops)
    if (reason == name) return message;
  return nullptr;
}

std::string speed_line(const TurnStats& s) {
  char line[96];
  std::snprintf(line, sizeof line, "  %.1f tok/s mean · %d measured\n",
                s.generation_rate_sum / s.generation_requests, s.generation_requests);
  return line;
}

}  // namespace

void TerminalFrontend::turn_end(const TurnStats& s) {
  if (composer_) composer_->set_activity("");
  end_thinking();
  markdown_.finish();
  t_.ensure_newline();
  if (const char* stopped = stop_message(s.stop_reason)) t_.styled(ansi::yellow, stopped);
  t_.flow(ansi::dim, "  " + turn_summary(s) + "\n");
  if (s.stop_reason != "cancelled") notify("Serane has finished");
  if (s.generation_requests) t_.styled(ansi::green, speed_line(s));
}

}  // namespace ax
