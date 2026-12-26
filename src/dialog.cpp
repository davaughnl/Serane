#include "dialog.hpp"

#include <termios.h>
#include <unistd.h>

#include "session_status.hpp"
#include "term_ui.hpp"
#include "util.hpp"

namespace ax {

namespace {

// Stops the terminal echoing what is typed, for as long as this exists.
class EchoOff {
 public:
  explicit EchoOff(bool wanted) {
    if (!wanted || tcgetattr(STDIN_FILENO, &before_) != 0) return;
    termios quiet = before_;
    quiet.c_lflag &= static_cast<tcflag_t>(~ECHO);
    hidden_ = tcsetattr(STDIN_FILENO, TCSANOW, &quiet) == 0;
    failed_ = !hidden_;
  }
  EchoOff(const EchoOff&) = delete;
  EchoOff& operator=(const EchoOff&) = delete;
  ~EchoOff() {
    if (hidden_) tcsetattr(STDIN_FILENO, TCSANOW, &before_);
  }
  bool hidden() const { return hidden_; }
  bool failed() const { return failed_; }

 private:
  termios before_{};
  bool hidden_ = false, failed_ = false;
};

void show(Term& term, const Question& q) {
  term.ensure_newline();
  term.styled(ansi::bold, visible(q.title) + "\n");
  if (!q.subtitle.empty()) term.styled(ansi::dim, visible(q.subtitle) + "\n");
  if (!q.text.empty()) term.styled(ansi::dim, "now: " + visible(q.text) + "  (enter keeps it)\n");
  term.out("› ");
}

}  // namespace

std::string trim(const std::string& s) { return trimmed(s); }

std::optional<std::string> TerminalDialog::pick(Choices choices) {
  const SessionStatus::Asking asking(status_, ProgramStatus::Kind::Question, choices.title);
  if (!choices.subtitle.empty()) choices.title += "\n" + choices.subtitle;
  const std::string command = choose_in_terminal(term_, choices);
  return command.empty() ? std::nullopt : std::optional(command);
}

std::optional<std::string> TerminalDialog::ask(const Question& q) {
  const SessionStatus::Asking asking(status_, q.secret ? ProgramStatus::Kind::Auth : ProgramStatus::Kind::Question, q.title);
  show(term_, q);
  std::string text;
  ReadResult read;
  {
    const EchoOff echo(q.secret);
    if (echo.failed()) {
      term_.styled(ansi::red, "can't hide what you type here, so it isn't asked for\n");
      return {};
    }
    read = read_line(text);
    if (echo.hidden() || read != ReadResult::Line) term_.out("\n");
  }
  term_.mark_line_start();
  if (read != ReadResult::Line) return {};
  text = trim(text);
  if (text.empty()) text = q.text;
  if (text.empty() && !q.optional) return {};
  return text;
}

void TerminalDialog::busy(const std::string& title, const std::string& detail) {
  term_.styled(ansi::dim, visible(title) + (detail.empty() ? "" : ": " + visible(detail)) + "\n");
}

}  // namespace ax
