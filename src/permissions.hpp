// What the user has allowed for good: "don't ask again" rules. They are kept per folder in ~/.serane, never inside the project.
#pragma once

#include <string>
#include <vector>

namespace ax {

// The always_key()s saved for this folder.
std::vector<std::string> saved_permissions(const std::string& cwd);
void save_permission(const std::string& cwd, const std::string& key);  // "" is ignored

// Answers "/permissions [remove <number>|all]" with lines to show.
std::vector<std::string> permissions_command(const std::string& cwd, const std::string& input);

}  // namespace ax
