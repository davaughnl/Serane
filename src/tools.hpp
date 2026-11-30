// The agent's local tools: read_file, write_file, edit_file, bash.
#pragma once

#include <atomic>
#include <string>
#include <vector>

#include "json.hpp"
#include "rpc.hpp"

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

// Runs argv (no shell) with stdin from /dev/null and stdout+stderr captured
// together, in its own process group; killed on timeout or cancel.
struct ProcResult {
  std::string output;
  size_t dropped = 0;  // bytes beyond the capture limit
  int code = -1;
  bool timed_out = false, interrupted = false;
  std::string spawn_error;
};
ProcResult run_process(const std::vector<std::string>& argv, const std::string& cwd, long timeout_ms,
                       const std::atomic<bool>* cancel = nullptr, const EnvList& env = {});

// Environment for git commands that run without approval: no fsmonitor, hooks,
// index writes or network, whatever the repository's own config says.
EnvList git_safe_env();

json::Value tool_definitions();
bool is_builtin_tool(const std::string& name);
bool tool_needs_approval(const std::string& name);
// True for shell commands that only read: a known read-only program (ls, rg,
// git status, ...) in a plain pipeline with no redirection, chaining or substitution.
bool is_read_only_command(const std::string& command);
// Whether a command may run unprompted in cwd: read-only and, if it uses git, the
// repository's config has only known-harmless keys (filters, textconv and similar
// settings run programs even for `git status`) and there are no submodules.
bool can_auto_run(const std::string& command, const std::string& cwd);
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
