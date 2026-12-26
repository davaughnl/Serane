// What the user has allowed for good: "don't ask again" rules and a project's MCP servers. Both are kept
// per folder in ~/.serane, never inside the project.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "mcp.hpp"

namespace ax {

// The always_key()s saved for this folder.
std::vector<std::string> saved_permissions(const std::string& cwd);
void save_permission(const std::string& cwd, const std::string& key);  // "" is ignored

// nullopt if every one of a project's servers is defined as it was when the user trusted it. Otherwise what
// changed since, or "" if the user never trusted any of them.
std::optional<std::string> server_changes(const std::string& cwd, const std::vector<McpServerConfig>& servers);
void trust_servers(const std::string& cwd, const std::vector<McpServerConfig>& servers);
// Drops the saved rules for these servers' tools.
void forget_tool_rules(const std::string& cwd, const std::vector<McpServerConfig>& servers);

// Answers "/permissions [remove <number>|all]" and "/mcp revoke <name>|all" (or other "/mcp ..." input) with lines to show.
std::vector<std::string> permissions_command(const std::string& cwd, const std::string& input);
std::vector<std::string> trusted_server_lines(const std::string& cwd);

}  // namespace ax
