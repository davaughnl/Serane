// The agent's local tools: read_file, write_file, edit_file, bash, process.
#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "json.hpp"
#include "rpc.hpp"

namespace ax {

struct ToolResult {
  std::string text;
  bool is_error = false;
  json::Value content;  // optional rich content (array of API blocks); overrides text
  // read_file: the lines it shows, how many the file has, and the first one that was too long to show in full.
  long first_line = 0, last_line = 0, total_lines = 0, cut_line = 0;
};

class Processes;

struct ToolContext {
  std::string cwd;  // absolute working directory for relative paths and commands
  const std::atomic<bool>* cancel = nullptr;
  Processes* processes = nullptr;  // without it, nothing bash starts outlives the call
};

// Runs argv (no shell) with stdin from /dev/null and stdout+stderr captured
// together, in its own process group; killed on timeout or cancel.
// With more output than the capture limit, the start and end are kept.
struct ProcResult {
  std::string output;
  size_t dropped = 0;  // bytes missing from the middle of `output`
  int code = -1;
  bool timed_out = false, interrupted = false;
  std::string spawn_error;
};
// When given, receives the output instead of it being captured; return false to kill the process.
using OutputSink = std::function<bool(std::string_view)>;
ProcResult run_process(const std::vector<std::string>& argv, const std::string& cwd, long timeout_ms,
                       const std::atomic<bool>* cancel = nullptr, const EnvList& env = {},
                       const OutputSink& sink = {}, bool new_session = false);

// Environment for git commands that run without approval: no fsmonitor, hooks,
// index writes or network, whatever the repository's own config says.
EnvList git_safe_env();

json::Value tool_definitions();
bool is_builtin_tool(const std::string& name);
// Whether a built-in tool call must be approved. Reads run unprompted inside the
// workspace, except for files that usually hold secrets.
// log_dir, if given, holds the output of commands the model ran, so reading it doesn't ask.
bool tool_needs_approval(const std::string& name, const json::Value& input, const std::string& cwd,
                         const std::string& log_dir = "");
// Whether reading this file needs approval: it usually holds secrets, or is outside
// cwd once symlinks are followed. False if it doesn't exist.
bool sensitive_file(const std::string& path, const std::string& cwd);
// Adds a note after a tool's result.
void append_note(ToolResult& result, const std::string& note);
// True for shell commands that only read: a known read-only program (ls, rg,
// git status, ...) in a plain pipeline with no redirection, chaining or substitution.
bool is_read_only_command(const std::string& command);
// Whether a command may run unprompted in cwd: read-only and, if it uses git, the
// repository's config has only known-harmless keys (filters, textconv and similar
// settings run programs even for `git status`) and there are no submodules. Commands
// that name a secret file or a path outside cwd ask. This is not a sandbox: a
// recursive search can still read a secret file it isn't given by name.
bool can_auto_run(const std::string& command, const std::string& cwd, const std::string& log_dir = "");
// What "always allow" remembers for this call ("" = can't be remembered, e.g. a
// chained shell command), and how to describe it to the user. For bash that is the
// exact command, except for `git add` and `git commit`, whose arguments can't name
// another program to run. For write_file and edit_file it is the tool, but only for
// ordinary files in cwd: anything outside once links are followed, hidden or secret
// always asks. So does any file if cwd contains the user's home folder.
std::string always_key(const std::string& name, const json::Value& input, const std::string& cwd);
std::string always_label(const std::string& name, const json::Value& input, const std::string& cwd);
// Whether a remembered key covers this call.
bool always_covers(const std::string& key, const std::string& name, const json::Value& input, const std::string& cwd);
std::string tool_summary(const std::string& name, const json::Value& input);

// A line diff: ' ' context, '-' removed, '+' added, '~' a note. Nothing that changes is left out.
struct DiffLine {
  char kind;
  std::string text;
};
std::vector<DiffLine> line_diff(const std::string& before, const std::string& after);
// Everything the user is approving: the whole command, diff or input, never shortened.
std::vector<DiffLine> approval_details(const std::string& name, const json::Value& input, const std::string& cwd);
// Replaces or creates a file, and its parent folders. If this fails, the old content is still there,
// except that `error` says so if a file that had to be overwritten in place couldn't be restored.
bool write_all(const std::string& path, const std::string& data, std::string& error);
// The current content of a file, or false if it can't be read.
bool current_text(const std::string& abs_path, std::string& out);
// Makes control characters and invisible or direction-changing Unicode visible, so
// text can't hide or disguise part of itself in a terminal. Keeps \n, \t and \r\n.
std::string visible(std::string_view s);
// At most the first `max` bytes of s, without cutting a character in two.
std::string clip_text(const std::string& s, size_t max);
// Absolute path a file tool's `path` refers to, or "" for other tools.
std::string tool_path(const ToolContext& ctx, const std::string& name, const json::Value& input);
ToolResult run_tool(const std::string& name, const json::Value& input, const ToolContext& ctx);

}  // namespace ax
