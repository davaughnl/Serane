// Edits to team.json made on the user's behalf, one role at a time. Everything else in the file is kept.
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "json.hpp"
#include "roles.hpp"

namespace ax {

// $SERANE_TEAM_FILE, or ~/.serane/team.json.
std::string user_team_file();
// Where a change to `role` goes: the file that defines it, or the user's own for a built-in role.
std::string role_file(const Role& role);

// Field names with their new values. A null value removes the field.
using Fields = std::vector<std::pair<std::string, json::Value>>;
// These write only if the resulting file is valid. set_role adds a missing role.
bool set_role(const std::string& path, const std::string& name, const Fields& fields, std::string& error);
bool remove_role(const std::string& path, const std::string& name, std::string& error);
bool set_team_enabled(const std::string& path, bool on, std::string& error);

// Who does a role's tasks: another agent or a provider's model. With neither, whatever the lead runs on.
struct RunsOn {
  std::string agent, provider, model;
};
// Field changes that move `role` to `where`, keeping its right to edit files and dropping its effort.
Fields runs_on_fields(const Role& role, const RunsOn& where);
// Field changes that grant or withdraw the right to edit files.
Fields edits_fields(const Role& role, bool edits);
// A free role name made from what the user typed ("UI Reviewer" gives "ui-reviewer"), or "" if nothing is usable.
std::string role_name(const std::string& typed, const TeamConfig& team);

}  // namespace ax
