// The agent's local tools: read_file, write_file, edit_file, bash.
#pragma once

#include <atomic>
#include <string>

#include "json.hpp"

namespace ax {

struct ToolResult {
  std::string text;
  bool is_error = false;
  json::Value content;  // optional rich content (array of API blocks); overrides text
};

struct ToolContext {
  std::string cwd;  // absolute working directory for relative paths and commands
  const std::atomic<bool>* cancel = nullptr;
};

json::Value tool_definitions();
bool is_builtin_tool(const std::string& name);
bool tool_needs_approval(const std::string& name);
// True for shell commands that only read: a known read-only program (ls, rg,
// git status, ...) in a plain pipeline with no redirection, chaining or substitution.
bool is_read_only_command(const std::string& command);
// What "always allow" remembers for this call ("" = can't be remembered, e.g. a
// chained shell command), and how to describe it to the user.
std::string always_key(const std::string& name, const json::Value& input);
std::string always_label(const std::string& name, const json::Value& input);
// Whether a remembered key covers this call.
bool always_covers(const std::string& key, const std::string& name, const json::Value& input);
std::string tool_summary(const std::string& name, const json::Value& input);
// Absolute path a file tool's `path` refers to, or "" for other tools.
std::string tool_path(const ToolContext& ctx, const std::string& name, const json::Value& input);
ToolResult run_tool(const std::string& name, const json::Value& input, const ToolContext& ctx);

}  // namespace ax
