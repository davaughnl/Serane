// Team mode at the terminal: loading team.json (project files need trust), `serane team` and /team.
#pragma once

#include <optional>
#include <string>

#include "roles.hpp"

namespace ax {

class Repl;
class Term;
struct Config;

// Loads the team.json files. A project's file counts only in a trusted folder, and `may_ask` allows asking for
// that trust. On an invalid file, prints why and returns false.
bool load_team_files(const std::string& cwd, Term& term, bool may_ask, TeamConfig& team);
// Enables team mode in `cfg` if `flag`, SERANE_TEAM or the files ask for it, once every role's provider checks
// out. The main provider must already be set. Prints why and returns false on a problem. With `lenient` (the
// user can fix things in the session), roles that aren't ready are dropped with a warning instead.
bool apply_team(Config& cfg, TeamConfig team, std::optional<bool> flag, Term& term, bool lenient = false);
// `serane team`: each role and whether it is ready.
void print_team(Term& term, const TeamConfig& team, const Config& cfg, bool on);
// Handles /team, /team on and /team off; false for any other input.
bool team_command(const std::string& input, Repl& repl);
// The interactive team editor (team_dialog.cpp). Needs repl.dialog.
void edit_team(Repl& repl);

}  // namespace ax
