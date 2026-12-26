#include "update_cli.hpp"

#include <cstdlib>

#include "rpc.hpp"

namespace ax {

bool update_command(const std::string& input, Term& term) {
  if (input != "/update") return false;
  const char* path = std::getenv("PATH");
  g_cancel.store(false);
  run_update(find_installation(own_path(), path ? path : ""), g_cancel, [&](const UpdateState& s) {
    const char* style = s.phase == UpdateState::Phase::Installed ? ansi::green
                        : s.phase == UpdateState::Phase::Failed  ? ansi::yellow
                                                                 : ansi::dim;
    term.styled(style, visible(describe(s)) + "\n");
  });
  g_cancel.store(false);
  return true;
}

void print_update_notice(const UpdateState& state, std::string& told, Term& term) {
  if (state.phase != UpdateState::Phase::Available || state.version == told) return;
  told = state.version;
  term.styled(ansi::yellow, describe(state));
  term.styled(ansi::dim, " · /update installs it\n");
}

}  // namespace ax
