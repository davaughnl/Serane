#include "dialog.hpp"

#include <termios.h>
#include <unistd.h>

#include "session_status.hpp"
#include "term_ui.hpp"

namespace ax {

std::string trim(const std::string& s) {
  const size_t from = s.find_first_not_of(" \t\r\n");
  return from == std::string::npos ? "" : s.substr(from, s.find_last_not_of(" \t\r\n") - from + 1);
}

std::optional<std::string> TerminalDialog::pick(Choices choices) {
  const SessionStatus::Asking asking(status_, ProgramStatus::Kind::Question, choices.title);
  if (!choices.subtitle.empty()) choices.title += "\n" + choices.subtitle;
  const std::string command = choose_in_terminal(term_, choices);
  if (command.empty()) return {};
  return command;
}

std::optional<std::string> TerminalDialog::ask(const Question& q) {
  const SessionStatus::Asking asking(status_, q.secret ? ProgramStatus::Kind::Auth : ProgramStatus::Kind::Question, q.title);
  term_.ensure_newline();
  term_.styled(ansi::bold, visible(q.title) + "\n");
  if (!q.subtitle.empty()) term_.styled(ansi::dim, visible(q.subtitle) + "\n");
  if (!q.text.empty()) term_.styled(ansi::dim, "now: " + visible(q.text) + "  (enter keeps it)\n");
  term_.out("› ");
  termios before{};
  const bool hide = q.secret && tcgetattr(STDIN_FILENO, &before) == 0;
  if (hide) {
    termios quiet = before;
    quiet.c_lflag &= static_cast<tcflag_t>(~ECHO);
    if (tcsetattr(STDIN_FILENO, TCSANOW, &quiet) != 0) {
      term_.styled(ansi::red, "can't hide what you type here, so it isn't asked for\n");
      return {};
    }
  }
  std::string text;
  const ReadResult r = read_line(text);
  if (hide) tcsetattr(STDIN_FILENO, TCSANOW, &before);
  if (hide || r != ReadResult::Line) term_.out("\n");
  term_.mark_line_start();
  if (r != ReadResult::Line) return {};
  text = trim(text);
  if (text.empty()) text = q.text;
  if (text.empty() && !q.optional) return {};
  return text;
}

void TerminalDialog::busy(const std::string& title, const std::string& detail) {
  term_.styled(ansi::dim, visible(title) + (detail.empty() ? "" : ": " + visible(detail)) + "\n");
}

}  // namespace ax
