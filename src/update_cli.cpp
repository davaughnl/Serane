#include "update_cli.hpp"

#include <cstdlib>
#include <string>

#include "rpc.hpp"

namespace ax {

namespace {

// How a line about an update in progress is shown.
const char* style_of(UpdateState::Phase phase) {
  switch (phase) {
    case UpdateState::Phase::Installed: return ansi::green;
    case UpdateState::Phase::Failed: return ansi::yellow;
    default: return ansi::dim;
  }
}

// Downloads and installs, saying how it goes.
void update_now(Term& term) {
  const char* path = std::getenv("PATH");
  const auto show = [&](const UpdateState& s) { term.styled(style_of(s.phase), visible(describe(s)) + "\n"); };
  g_cancel.store(false);
  run_update(find_installation(own_path(), path ? path : ""), g_cancel, show);
  g_cancel.store(false);
}

}  // namespace

bool update_command(const std::string& input, Term& term) {
  const bool asked = input == "/update";
  if (asked) update_now(term);
  return asked;
}

void print_update_notice(const UpdateState& state, std::string& told, Term& term) {
  const bool news = state.phase == UpdateState::Phase::Available && state.version != told;
  if (!news) return;
  told = state.version;
  term.styled(ansi::yellow, describe(state));
  term.styled(ansi::dim, " · /update installs it\n");
}

}  // namespace ax
