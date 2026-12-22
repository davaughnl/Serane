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

}  // namespace ax::ui
