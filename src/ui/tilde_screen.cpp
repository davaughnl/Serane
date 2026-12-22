#include "ui/tilde_screen.hpp"

#include "display_path.hpp"

namespace ax::ui {

namespace {
std::vector<Styled> tilde(std::vector<Styled> pieces) {
  for (Styled& p : pieces) p.text = tilde_home(p.text);
  return pieces;
}

std::vector<DiffLine> tilde(std::vector<DiffLine> lines) {
  for (DiffLine& l : lines) l.text = tilde_home(l.text);
  return lines;
}
}  // namespace

void TildeScreen::user(const std::string& text) { to_.user(tilde_home(text)); }
void TildeScreen::command_start(const std::string& text) { to_.command_start(tilde_home(text)); }
void TildeScreen::command_output(const std::vector<Styled>& pieces) { to_.command_output(tilde(pieces)); }
void TildeScreen::reply(const std::string& text) { to_.reply(tilde_home(text)); }
void TildeScreen::note(const std::vector<Styled>& pieces) { to_.note(tilde(pieces)); }
void TildeScreen::turn_end(const std::string& why) { to_.turn_end(tilde_home(why)); }

void TildeScreen::tool_start(const ToolCall& call) {
  ToolCall shown = call;
  shown.target = tilde_home(shown.target);
  shown.diff = tilde(std::move(shown.diff));
  to_.tool_start(shown);
}

void TildeScreen::approve(const std::string& id, const std::string& always, const std::vector<DiffLine>& details) {
  to_.approve(id, tilde_home(always), tilde(details));
}

void TildeScreen::tool_output(const std::string& id, const std::string& text) { to_.tool_output(id, tilde_home(text)); }

void TildeScreen::tool_end(const std::string& id, const ToolDone& result) {
  ToolDone shown = result;
  shown.output = tilde_home(shown.output);
  to_.tool_end(id, shown);
}

void TildeScreen::choose(Choices choices) {
  choices.title = tilde_home(choices.title);
  choices.subtitle = tilde_home(choices.subtitle);
  for (Choice& c : choices.items) c.label = tilde_home(c.label), c.detail = tilde_home(c.detail);  // not .command: it is run
  to_.choose(std::move(choices));
}

void TildeScreen::ask(const Question& question) {
  Question shown = question;
  shown.title = tilde_home(shown.title);
  shown.subtitle = tilde_home(shown.subtitle);
  shown.placeholder = tilde_home(shown.placeholder);  // not .text: it is what the answer starts from
  to_.ask(shown);
}

void TildeScreen::busy(const std::string& title, const std::string& detail) { to_.busy(tilde_home(title), tilde_home(detail)); }

}  // namespace ax::ui
