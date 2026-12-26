// How much the model may do without asking. One place that names the modes, says what each
// lets through, and knows which commands count as everyday development work.
#pragma once
#include <string>
#include <vector>

#include "diff.hpp"
#include "json.hpp"

namespace ax {

enum class ApprovalMode {
  Auto,  // edits, builds, tests and reads outside the workspace; secrets and risky commands still ask
  Ask,   // asks for everything but reading the workspace
  Read,  // also reads outside it; every change asks
  Sudo,  // never asks
};

struct ApprovalModeInfo {
  ApprovalMode mode;
  const char* name;
  const char* about;
};
// Every mode, default first.
const std::vector<ApprovalModeInfo>& approval_modes();
std::string approval_mode_name(ApprovalMode mode);
// The mode names in display order, for help and errors: "auto, ask, read or sudo".
// Built from approval_modes(), so the order can only change in one place.
std::string approval_mode_names();
bool parse_approval_mode(const std::string& name, ApprovalMode& out);
// $SERANE_APPROVALS if it names a mode, else auto.
ApprovalMode default_approval_mode();

// What a mode lets run without a question, on top of reading the workspace.
struct AutoPolicy {
  bool edits = false;    // write_file and edit_file on ordinary files in cwd (undo can put them back)
  bool outside = false;  // reading outside cwd, except secrets and hidden files in the home folder
  bool dev = false;      // builds, tests and folder housekeeping in cwd (see dev_command)
};
AutoPolicy auto_policy(ApprovalMode mode);

// Whether one command's words are everyday work in the workspace: building, testing, running
// its own scripts, or making folders and files. They run the workspace's code, which the model
// can edit anyway once edits run unprompted, so they are only allowed alongside `edits`.
// Paths in them are still checked by the caller, and must stay in cwd.
bool dev_command(const std::vector<std::string>& words);

// ---------------------------------------------------------------- tool calls

// The gx app's tool that a call to its gx_use_tool is for ("" for other tools, or if that isn't clear).
std::string gx_tool(const std::string& name, const json::Value& input);
// Whether this call to one of the gx app's tools only looks, so it needs no approval.
bool gx_tool_only_reads(const std::string& name, const json::Value& input);

// Whether a built-in tool call must be approved. Reads run unprompted inside the
// workspace, except for files that usually hold secrets.
// log_dir, if given, holds the output of commands the model ran, so reading it doesn't ask.
// `policy` lets more through, as an approval mode allows (see approvals.hpp).
bool tool_needs_approval(const std::string& name, const json::Value& input, const std::string& cwd,
                         const std::string& log_dir = "", const AutoPolicy& policy = {});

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

// Everything the user is approving: the whole command, diff or input, never shortened.
std::vector<DiffLine> approval_details(const std::string& name, const json::Value& input, const std::string& cwd);

}  // namespace ax
