// /update and the notice of a new version, in the terminal.
#pragma once

#include <string>

#include "term_ui.hpp"
#include "update.hpp"

namespace ax {

// Runs `input` if it's /update, and returns true. Ctrl-C stops it.
bool update_command(const std::string& input, Term& term);
// Says a new version is available, if it is and `told` isn't already that one.
void print_update_notice(const UpdateState& state, std::string& told, Term& term);

}  // namespace ax
