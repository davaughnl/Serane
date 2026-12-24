// Changing team.json for the user, a role at a time. What else is in the file stays as it is.
#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "json.hpp"
#include "roles.hpp"

namespace ax {

// ~/.pikachu/team.json, or $PIKACHU_TEAM_FILE.
std::string user_team_file();
// The file to change for this role: where it is defined, or the user's own for a built-in one.
std::string role_file(const Role& role);

// Null removes a field.
using Fields = std::vector<std::pair<std::string, json::Value>>;
// Changes a role's fields, and adds the role if it isn't there. Nothing is written unless the result is valid.
bool set_role(const std::string& path, const std::string& name, const Fields& fields, std::string& error);
bool remove_role(const std::string& path, const std::string& name, std::string& error);
bool set_team_enabled(const std::string& path, bool on, std::string& error);

// What does a role's tasks: another agent, a provider's model, or, with neither, whatever the lead runs on.
struct RunsOn {
  std::string agent, provider, model;
};
// The fields that move `role` there. It keeps whether it may change files, and starts with the new one's own effort.
Fields runs_on_fields(const Role& role, const RunsOn& where);
// The fields that let it change files, or stop it.
Fields edits_fields(const Role& role, bool edits);
// Turns what a user typed into a role name that isn't taken: "UI Reviewer" becomes "ui-reviewer". "" if nothing is left.
std::string role_name(const std::string& typed, const TeamConfig& team);

}  // namespace ax
