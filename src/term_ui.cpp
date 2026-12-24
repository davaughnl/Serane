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

#include "composer.hpp"
#include "display_path.hpp"
#include "session_status.hpp"
#include "notify.hpp"
#include "turn_summary.hpp"

namespace ax {

namespace {
// Waits for stdin, or for wait->ready(). Returns Line when stdin can be read.
ReadResult wait_idle(const IdleWait& wait) {
  for (;;) {
    if (wait.ready()) return ReadResult::Woken;
    pollfd fds[2] = {{STDIN_FILENO, POLLIN, 0}, {wait.fd, POLLIN, 0}};
    const long timeout = wait.timeout ? wait.timeout() : -1;
    if (wait.ready()) return ReadResult::Woken;  // the timeout may have made something due
    const int n = poll(fds, 2, timeout > INT32_MAX ? -1 : static_cast<int>(timeout));
    if (n < 0 && errno == EINTR) {
      if (g_cancel.exchange(false)) return ReadResult::Interrupted;
      continue;
    }
    if (fds[1].revents & POLLIN) {  // a signal: look again, and don't spin on it
      char buf[64];
      while (::read(wait.fd, buf, sizeof buf) > 0) {}
    }
    if (n > 0 && fds[0].revents) return ReadResult::Line;
  }
}
}  // namespace

ReadResult read_line(std::string& line, const IdleWait* wait) {
  line.clear();
  if (wait && wait->fd >= 0) {
    // The terminal is line-buffered: until Enter, typing isn't readable, so a wake can come in while the user
    // types. What they typed stays in the terminal's buffer, and the message box picks it up.
    const ReadResult r = wait_idle(*wait);
    if (r != ReadResult::Line) return r;
  }
  char c;
  for (;;) {
    ssize_t r = ::read(STDIN_FILENO, &c, 1);
    if (r == 1) {
      if (c == '\n') return ReadResult::Line;
      line.push_back(c);
    } else if (r == 0) {
      return line.empty() ? ReadResult::Eof : ReadResult::Line;
    } else if (errno == EINTR) {
      if (g_cancel.exchange(false)) {
        line.clear();
        return ReadResult::Interrupted;
      }
    } else {
      return ReadResult::Eof;
    }
  }
}

namespace {
std::atomic<bool> g_screen_owned{false};
}  // namespace

bool can_ask_user() { return isatty(STDIN_FILENO) && !g_screen_owned.load(); }

void set_screen_owned(bool owned) { g_screen_owned.store(owned); }

void discard_pending_input() {
  if (isatty(STDIN_FILENO)) tcflush(STDIN_FILENO, TCIFLUSH);
}

ReadResult read_prompt(std::string& input, Term& term, const IdleWait* wait) {
  input.clear();
  std::string line;
  ReadResult r;
  for (bool first = true;; first = false) {
    r = read_line(line, first ? wait : nullptr);
    if (r == ReadResult::Woken) return r;
    if (r != ReadResult::Line) break;
    bool more = false;
    if (!line.empty() && line.back() == '\\') {
      line.pop_back();
      more = true;
      term.out("  ");
    } else if (isatty(STDIN_FILENO)) {
      // A paste delivers its lines at once; typed lines never arrive this fast.
      pollfd p{STDIN_FILENO, POLLIN, 0};
      more = poll(&p, 1, 15) > 0 && (p.revents & POLLIN);
    }
    input += line;
    if (!more) break;
    input += "\n";
  }
  term.mark_line_start();
  if (r == ReadResult::Interrupted) return r;
  return (r == ReadResult::Line || !input.empty()) ? ReadResult::Line : ReadResult::Eof;
}

std::string fmt_tokens(int64_t n) {
  char buf[32];
  if (n >= 1000000) std::snprintf(buf, sizeof buf, "%.1fM", n / 1e6);
  else if (n >= 1000) std::snprintf(buf, sizeof buf, "%.1fk", n / 1e3);
  else std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(n));
  return buf;
}

void Term::out(std::string_view s) {
  if (s.empty()) return;
  std::lock_guard<std::recursive_mutex> g(mu_);
  const std::string safe = tilde_home(visible(s));
  last_ = safe.back();
  if (sink_) return sink_(safe, style_);
  std::fwrite(safe.data(), 1, safe.size(), stdout);
  std::fflush(stdout);
}

namespace {
int terminal_columns() {
  winsize ws{};
  return ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 ? ws.ws_col : 0;
}

TermMarkdown markdown_on(Term& term) {
  return TermMarkdown([&term](const std::string& style, std::string_view text) {
    if (style.empty()) term.out(text);
    else term.styled(style.c_str(), text);
  }, terminal_columns());
}
}  // namespace

void Term::reply(std::string_view s) {
  std::lock_guard<std::recursive_mutex> g(mu_);
  if (!sink_ && !color_) return out(s);
  if (!sink_) {
    TermMarkdown md = markdown_on(*this);
    md.feed(s);
    return md.finish();
  }
  const std::string safe = tilde_home(visible(s));
  if (safe.empty()) return;
  last_ = safe.back();
  sink_(safe, ansi::markdown);
}

void Term::set_sink(Sink sink, std::function<void(const std::string&)> reports) {
  std::lock_guard<std::recursive_mutex> g(mu_);
  sink_ = std::move(sink);
  reports_ = std::move(reports);
  style_ = nullptr;
}

void Term::report(const std::string& sequence) {
  std::lock_guard<std::recursive_mutex> g(mu_);
  if (reports_) return reports_(sequence);
  control(sequence);
}

void Term::diff(const std::vector<DiffLine>& lines) {
  std::lock_guard<std::recursive_mutex> g(mu_);
  ensure_newline();
  for (const DiffLine& l : lines) {
    if (l.kind == '-') styled(ansi::red, "    - " + l.text + "\n");
    else if (l.kind == '+') styled(ansi::green, "    + " + l.text + "\n");
    else if (l.kind == '~') styled(ansi::bold, "    " + l.text + "\n");
    else out("      " + l.text + "\n");
  }
}

void Term::style(const char* code) {
  std::lock_guard<std::recursive_mutex> g(mu_);
  style_ = std::strcmp(code, ansi::reset) == 0 ? nullptr : code;
  if (!color_ || sink_) return;
  std::fputs(code, stdout);
}

void Term::control(const std::string& codes) {
  std::lock_guard<std::recursive_mutex> g(mu_);
  if (sink_) return;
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
  size_t pos = 0;
  int shown = 0;
  while (pos < text.size() && shown < max_lines) {
    size_t nl = text.find('\n', pos);
    std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    if (line.size() > 160) line = line.substr(0, 160) + "…";
    out((shown == 0 ? "  ⎿ " : "    ") + line + "\n");
    ++shown;
    if (nl == std::string::npos) {
      pos = text.size();
      break;
    }
    pos = nl + 1;
  }
  if (pos < text.size() && shown == max_lines) out("    …\n");
  style(ansi::reset);
}

TerminalFrontend::TerminalFrontend(Term& term, bool show_thinking)
    : markdown_(markdown_on(term)), t_(term), show_thinking_(show_thinking) {}

void TerminalFrontend::end_reply() { markdown_.finish(); }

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
  const size_t nl = text.find_last_of('\n', end);
  const size_t start = nl == std::string_view::npos ? 0 : nl + 1;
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
    markdown_.set_width(terminal_columns());
  } else if (type == "thinking" && show_thinking_) {
    t_.ensure_newline();
    t_.style(ansi::dim);
    in_thinking_ = true;
  }
}

void TerminalFrontend::text_delta(std::string_view text) {
  if (t_.color()) markdown_.feed(text);
  else t_.out(text);
}

void TerminalFrontend::thinking_delta(std::string_view text) {
  if (show_thinking_) t_.out(text);
}

void TerminalFrontend::block_stop(const json::Value& b) {
  const std::string& type = b["type"].as_str();
  if (type == "compaction") {
    t_.styled(ansi::dim, b["content"].is_null() ? "[compaction skipped]\n" : "[context compacted]\n");
  } else if (type == "thinking" && in_thinking_) {
    t_.style(ansi::reset);
    in_thinking_ = false;
    t_.ensure_newline();
  } else if (type == "text") {
    end_reply();
    t_.ensure_newline();
  }
}

void TerminalFrontend::reply_discarded() {
  end_thinking();
  end_reply();
  t_.ensure_newline();
  t_.styled(ansi::yellow, "[the reply was cut off; ignore it, pikachu is asking again]\n");
}

void TerminalFrontend::tool_start(const std::string&, const std::string& name, const json::Value& input) {
  if (composer_) composer_->set_activity("");
  end_reply();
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

Frontend::Approval TerminalFrontend::approve(const std::string&, const std::string& name, const json::Value& input,
                                             const std::string& about, std::string& feedback) {
  feedback.clear();
  if (!can_ask_user()) {
    if (!about.empty()) t_.styled(ansi::dim, "  " + visible(about) + "\n");
    t_.styled(ansi::yellow, "  denied: approval needs a terminal (stdin is not a TTY); pass -y to allow tools\n");
    return Approval::Deny;
  }
  const SessionStatus::Asking asking(status_, name, input, about);
  // So that what is typed into the message box can't be an answer.
  struct Closed {
    Composer* c;
    explicit Closed(Composer* composer) : c(composer) { if (c) c->close(); }
    ~Closed() { if (c) c->open(); }
  } closed(composer_);
  std::string scope = always_label(name, input, "");
  if (!about.empty()) t_.styled(ansi::dim, "  " + visible(about) + "\n");
  t_.diff(approval_details(name, input, ""));
  notify("Pikachu needs your approval");
  discard_pending_input();
  Choices choices{"  allow " + name + "?"};
  choices.items.push_back({"Yes", "", "y", 'y'});
  if (!scope.empty()) choices.items.push_back({"Yes, and don't ask again", "for " + scope, "a", 'a'});
  choices.items.push_back({"No", "", "n", 'n'});
  choices.items.push_back({"No, and tell pikachu what to do instead", "", "tell", 0});
  choices.typed = static_cast<long>(choices.items.size() - 1);
  choices.typed_prompt = "or type what to do instead: ";
  const Picked pick = pick_in_terminal(t_, choices);
  turn_started();
  if (pick.command == "y") return Approval::Allow;
  if (pick.command == "a") return Approval::AllowAlways;
  if (pick.interrupted) g_cancel.store(true);  // Ctrl-C at the question cancels the turn
  feedback = pick.command == "tell" ? pick.text : "";
  return Approval::Deny;  // no, esc or ctrl-c
}

void TerminalFrontend::tool_end(const std::string&, const std::string&, const json::Value&, const ToolResult& r) {
  if (composer_) composer_->set_activity("");
  t_.preview(r.text, r.is_error);
}

void TerminalFrontend::notice(Level level, const std::string& message) {
  t_.ensure_newline();
  const char* c = level == Level::Error ? ansi::red : level == Level::Warn ? ansi::yellow : ansi::dim;
  t_.styled(c, (level == Level::Error ? "error: " : "") + message + "\n");
}

void TerminalFrontend::end_thinking() {
  if (in_thinking_) t_.style(ansi::reset);
  in_thinking_ = false;
}

std::vector<std::string> TerminalFrontend::take_messages() {
  if (!composer_) return {};
  std::vector<std::string> out = composer_->take();
  if (!out.empty()) end_thinking(), end_reply(), turn_started();
  for (const auto& m : out) t_.prompt(m);
  return out;
}

void TerminalFrontend::files_changed(size_t files) {
  t_.styled(ansi::dim, "  " + std::to_string(files) + (files == 1 ? " file" : " files") + " changed · " +
                           (composer_ ? "/undo" : "pikachu undo") + " puts " + (files == 1 ? "it" : "them") + " back\n");
}

const std::atomic<bool>* TerminalFrontend::send_now() const { return composer_ ? &composer_->send_now : nullptr; }

void TerminalFrontend::turn_end(const TurnStats& s) {
  if (composer_) composer_->set_activity("");
  end_thinking();
  end_reply();
  t_.ensure_newline();
  if (s.stop_reason == "cancelled") t_.styled(ansi::yellow, "[interrupted]\n");
  else if (s.stop_reason == "max_tokens") t_.styled(ansi::yellow, "[response hit max_tokens]\n");
  else if (s.stop_reason == "model_context_window_exceeded")
    t_.styled(ansi::yellow, "[response cut off: the context window is full]\n");
  t_.styled(ansi::dim, "  " + turn_summary(s) + "\n");
  if (s.stop_reason != "cancelled") notify("Pikachu has finished");
  if (s.generation_requests) {
    char line[96];
    std::snprintf(line, sizeof line, "  %.1f tok/s mean · %d measured\n",
                  s.generation_rate_sum / s.generation_requests, s.generation_requests);
    t_.styled(ansi::green, line);
  }
}

}  // namespace ax
