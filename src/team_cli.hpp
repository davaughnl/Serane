// Team mode in the terminal: reading team.json (with trust for a project file), `pikachu team` and /team.
#pragma once

#include <optional>
#include <string>

#include "roles.hpp"

namespace ax {

class Agent;
class Term;
struct Config;

// Loads the team.json files. A project file is used only in a trusted folder; with `may_ask`, the user is
// asked to trust it. Prints why and returns false if a file is invalid.
bool load_team_files(const std::string& cwd, Term& term, bool may_ask, TeamConfig& team);
// Turns team mode on in `cfg` if `flag`, PIKACHU_TEAM or the files say so, after checking every role's provider.
// Call it once the main provider is set. Prints why and returns false on a problem.
bool apply_team(Config& cfg, const TeamConfig& team, std::optional<bool> flag, Term& term);
// `pikachu team`: the roles and whether each is ready.
void print_team(Term& term, const TeamConfig& team, const Config& cfg, bool on);
// /team, /team on, /team off. Returns false if `input` is something else.
bool team_command(const std::string& input, Agent& agent, Term& term);

}  // namespace ax
