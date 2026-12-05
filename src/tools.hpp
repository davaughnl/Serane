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
  std::string verification;  // command feedback, separate from untrusted raw output
  std::string file_digest;   // exact bytes read or written, before rendering/truncation
};

class Processes;

struct ToolContext {
  std::string cwd;  // absolute working directory for relative paths and commands
  const std::atomic<bool>* cancel = nullptr;
  Processes* processes = nullptr;  // without it, nothing bash starts outlives the call
  // Set when the user has sent a message: stop waiting for commands, but leave them running.
  const std::atomic<bool>* stop_waiting = nullptr;
  // Makes the MCP calls that a command asks for while bash waits for it; see calls.hpp. Optional.
  std::function<json::Value(const json::Value& call)> on_call;
  bool verification = false;
  bool tool_previews = false;
  std::function<std::string()> before_replace;  // last check before replacing a file; empty means allowed
};

// Runs argv (no shell) with stdin from /dev/null and stdout+stderr captured
// together, in its own process group; killed on timeout or cancel. stdin_fd and stderr_fd, if given,
// are used for those instead.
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
                       const OutputSink& sink = {}, bool new_session = false, int stdin_fd = -1,
                       int stderr_fd = -1);

// Environment for git commands that run without approval: no fsmonitor, hooks,
// index writes or network, whatever the repository's own config says.
EnvList git_safe_env();

json::Value tool_definitions();
// The one tool for finding and calling MCP tools; see mcp_catalog.hpp.
json::Value mcp_tool_definition();
// If this is a call to an MCP tool through `mcp`, gets that tool and its input. Everything to do with
// the call (approval, undo, what the user sees) must use those instead.
bool unwrap_mcp(const std::string& name, const json::Value& input, std::string& tool, json::Value& tool_input);
// The gx app's tool that a call to its gx_use_tool is for ("" for other tools, or if that isn't clear).
std::string gx_tool(const std::string& name, const json::Value& input);
// Whether this call to one of the gx app's tools only looks, so it needs no approval.
bool gx_tool_only_reads(const std::string& name, const json::Value& input);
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
// git status, ...), or several joined by | || && ; or newlines, with no substitution
// and no redirection except to /dev/null or between stdout and stderr.
bool is_read_only_command(const std::string& command);
// Whether a command may run unprompted in cwd: read-only and, if it uses git, the
// repository's config has only known-harmless keys (filters, textconv and similar
// settings run programs even for `git status`) and there are no submodules. Commands
// that name a secret file, or a path outside cwd and downloaded dependencies' source, ask,
// and so does cd to anywhere but cwd. This is not a sandbox: a
// recursive search can still read a secret file it isn't given by name.
bool can_auto_run(const std::string& command, const std::string& cwd, const std::string& log_dir = "");
// What "always allow" remembers for this call ("" = can't be remembered, e.g. typing
// into a process), and how to describe it to the user. For the gx app's gx_use_tool it
// depends on the tool behind it (see gx_tool). For bash it is the exact command, except for `git add` and `git commit`, whose arguments can't name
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
bool write_all(const std::string& path, const std::string& data, std::string& error,
               const std::function<std::string()>& before_replace = {});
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
