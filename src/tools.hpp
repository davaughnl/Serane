// The agent's local tools: search, read_file, write_file, edit_file, apply_patch, bash, process.
#pragma once

#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "json.hpp"
#include "rpc.hpp"

namespace ax {

// A file a call wrote or deleted (absolute path), so feedback and undo see every file of a multi-file call.
struct FileChange {
  std::string path;
  std::string digest;  // of what was written; empty when deleted
  bool whole = false;  // the model wrote all of it, so it has seen all of it
  bool deleted = false;
};

struct ToolResult {
  std::string text;
  bool is_error = false;
  json::Value content;  // optional rich content (array of API blocks); overrides text
  // read_file: the lines it shows, how many the file has, and the first one that was too long to show in full.
  long first_line = 0, last_line = 0, total_lines = 0, cut_line = 0;
  std::string verification;  // command feedback, separate from untrusted raw output
  std::string file_digest;   // exact bytes read or written, before rendering/truncation
  std::vector<FileChange> changes;  // apply_patch: every file it changed
  // bash and process: the process still running (0 if none), or its exit code once it ended.
  int process = 0;
  std::optional<int> exit_code;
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
  std::function<void(std::string_view text)> on_output;  // what bash's command prints while it runs, from another thread
};

// The always-sent core tools. Less-used tools (write_file, edit_file, process, web_*) are not
// sent every request: the model calls them through the `tools` loader, like MCP tools through
// `mcp`, and can ask it for a full definition. That keeps the fixed prefix small.
json::Value tool_definitions();
json::Value lazy_tool_definitions();  // write_file, edit_file, process: full definitions, on demand
// The loader for the on-demand tools allowed here (any of write_file, edit_file, process,
// web_search, web_fetch).
// terse: exec-primary mode, where exec's description already carries the signatures.
json::Value loader_tool_definition(const std::vector<std::string>& allowed, bool terse = false);
bool is_lazy_tool(const std::string& name);
// If this is a call through the `tools` loader, gets that tool and its input, so approval, undo,
// hooks and the user's view all see the real tool. Describe calls are not unwrapped.
bool unwrap_lazy(const std::string& name, const json::Value& input, std::string& tool, json::Value& tool_input);
// The one tool for finding and calling MCP tools; see mcp_catalog.hpp.
json::Value mcp_tool_definition();
// If this is a call to an MCP tool through `mcp`, gets that tool and its input. Everything to do with
// the call (approval, undo, what the user sees) must use those instead.
bool unwrap_mcp(const std::string& name, const json::Value& input, std::string& tool, json::Value& tool_input);
bool is_builtin_tool(const std::string& name);
// Adds a note after a tool's result.
void append_note(ToolResult& result, const std::string& note);
std::string tool_summary(const std::string& name, const json::Value& input);

// Makes control characters and invisible or direction-changing Unicode visible, so
// text can't hide or disguise part of itself in a terminal. Keeps \n, \t and \r\n.
std::string visible(std::string_view s);
// At most the first `max` bytes of s, without cutting a character in two.
std::string clip_text(const std::string& s, size_t max);
// Lines as an editor counts them: a last line without a newline still counts.
size_t count_lines(std::string_view s);
std::string lines_text(std::string_view s);  // "1 line", "42 lines"
// Absolute path a file tool's `path` refers to, or "" for other tools and for apply_patch.
std::string tool_path(const ToolContext& ctx, const std::string& name, const json::Value& input);
// Tools that only change the files their input names: write_file, edit_file and apply_patch.
bool is_file_write_tool(const std::string& name);
// Absolute paths of every file a file tool's call names (apply_patch: all of them, move targets too).
std::vector<std::string> tool_paths(const ToolContext& ctx, const std::string& name, const json::Value& input);
// A tool's path argument made absolute: relative to ctx.cwd, with ~ for the home folder.
std::string resolve_tool_path(const ToolContext& ctx, const std::string& path);
ToolResult run_tool(const std::string& name, const json::Value& input, const ToolContext& ctx);

}  // namespace ax
