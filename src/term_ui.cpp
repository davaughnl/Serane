#include "term_ui.hpp"

#include <poll.h>
#include <termios.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>

namespace ax {

ReadResult read_line(std::string& line) {
  line.clear();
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

bool can_ask_user() { return isatty(STDIN_FILENO); }

void discard_pending_input() {
  if (isatty(STDIN_FILENO)) tcflush(STDIN_FILENO, TCIFLUSH);
}

ReadResult read_prompt(std::string& input, Term& term) {
  input.clear();
  std::string line;
  ReadResult r;
  for (;;) {
    r = read_line(line);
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
  const std::string safe = visible(s);
  std::fwrite(safe.data(), 1, safe.size(), stdout);
  std::fflush(stdout);
  last_ = safe.back();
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
  if (!color_) return;
  std::lock_guard<std::recursive_mutex> g(mu_);
  std::fputs(code, stdout);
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

void TerminalFrontend::block_start(const std::string& type) {
  if (type == "compaction") {
    t_.ensure_newline();
    t_.styled(ansi::dim, "[compacting context…]\n");
  } else if (type == "text") {
    t_.ensure_newline();
  } else if (type == "thinking" && show_thinking_) {
    t_.ensure_newline();
    t_.style(ansi::dim);
    in_thinking_ = true;
  }
}

void TerminalFrontend::text_delta(std::string_view text) { t_.out(text); }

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
    t_.ensure_newline();
  }
}

void TerminalFrontend::reply_discarded() {
  if (in_thinking_) t_.style(ansi::reset);
  in_thinking_ = false;
  t_.ensure_newline();
  t_.styled(ansi::yellow, "[the reply was cut off; ignore it, ax is asking again]\n");
}

void TerminalFrontend::tool_start(const std::string&, const std::string& name, const json::Value& input) {
  t_.ensure_newline();
  t_.styled(ansi::cyan, "● ");
  t_.styled(ansi::bold, name);
  t_.out(" " + tool_summary(name, input) + "\n");
}

Frontend::Approval TerminalFrontend::approve(const std::string&, const std::string& name, const json::Value& input,
                                             const std::string& about, std::string& feedback) {
  feedback.clear();
  if (!can_ask_user()) {
    t_.styled(ansi::yellow, "  denied: approval needs a terminal (stdin is not a TTY); pass -y to allow tools\n");
    return Approval::Deny;
  }
  std::string scope = always_label(name, input, "");
  if (!about.empty()) t_.styled(ansi::dim, "  " + visible(about) + "\n");
  t_.diff(approval_details(name, input, ""));
  discard_pending_input();
  for (;;) {
    t_.styled(ansi::yellow, "  allow " + name + "? ");
    t_.styled(ansi::dim, std::string("[y]es") + (scope.empty() ? "" : "  [a]lways for " + scope) +
                             "  [n]o, or type feedback: ");
    std::string ans;
    ReadResult r = read_line(ans);
    t_.mark_line_start();
    if (r == ReadResult::Interrupted) {
      g_cancel.store(true);  // Ctrl-C at the prompt cancels the turn
      t_.out("\n");
      return Approval::Deny;
    }
    if (r != ReadResult::Line) {
      t_.out("\n");
      return Approval::Deny;
    }
    if (ans == "y" || ans == "Y" || ans == "yes") return Approval::Allow;
    if (!scope.empty() && (ans == "a" || ans == "A" || ans == "always")) return Approval::AllowAlways;
    if (ans == "n" || ans == "N" || ans == "no") return Approval::Deny;
    if (ans.find_first_not_of(" \t") == std::string::npos) continue;  // Enter alone never approves
    feedback = ans;
    return Approval::Deny;
  }
}

void TerminalFrontend::tool_end(const std::string&, const std::string&, const json::Value&, const ToolResult& r) {
  t_.preview(r.text, r.is_error);
}

void TerminalFrontend::notice(Level level, const std::string& message) {
  t_.ensure_newline();
  const char* c = level == Level::Error ? ansi::red : level == Level::Warn ? ansi::yellow : ansi::dim;
  t_.styled(c, (level == Level::Error ? "error: " : "") + message + "\n");
}

void TerminalFrontend::turn_end(const TurnStats& s) {
  if (in_thinking_) {
    t_.style(ansi::reset);
    in_thinking_ = false;
  }
  t_.ensure_newline();
  if (s.stop_reason == "cancelled") t_.styled(ansi::yellow, "[interrupted]\n");
  else if (s.stop_reason == "max_tokens") t_.styled(ansi::yellow, "[response hit max_tokens]\n");
  else if (s.stop_reason == "model_context_window_exceeded")
    t_.styled(ansi::yellow, "[response cut off: the context window is full]\n");
  char line[200];
  std::snprintf(line, sizeof line, "  %.1fs · in %s (cache read %s, write %s) · out %s\n", s.seconds,
                fmt_tokens(s.usage.input).c_str(), fmt_tokens(s.usage.cache_read).c_str(),
                fmt_tokens(s.usage.cache_write).c_str(), fmt_tokens(s.usage.output).c_str());
  t_.styled(ansi::dim, line);
}

}  // namespace ax
