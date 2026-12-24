// One team task done by another agent (Claude Code, Codex, Grok...) instead of a pikachu child agent. The agent
// brings its own sign-in, model and tools, and is driven over ACP without a user interface of its own.
//
// pikachu can't limit another agent's tools, so it works in a private copy of the project (project_copy.hpp),
// and only changes to the task's files are taken back, under the session's approval mode.
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "acp.hpp"
#include "approvals.hpp"
#include "json.hpp"

namespace ax {

class Frontend;
class HookRunner;

struct AgentTask {
  AcpAgentSpec agent;
  std::string model, effort;       // "" for the agent's own choice
  std::string brief;
  std::string cwd;                 // the project's
  std::vector<std::string> files;  // canonical absolute paths it may change
  ApprovalMode approvals = ApprovalMode::Ask;
  // Plugins' pre_tool hooks. They check what the agent asks about and each change that is taken back, but can't see
  // the rest of what it does in its copy.
  std::shared_ptr<const HookRunner> hooks;
  std::string role;
};

struct AgentOutcome {
  std::string stop = "error";  // as from Agent::run_turn
  std::string report;          // its last message
  std::string failure;         // why it couldn't run or finish, or ""
  std::string notes;           // what happened to its changes, from pikachu
  std::string cost;            // as the agent states it, or ""
};

// Runs the task to its end. `fe` gets what it does and what must be approved. For a worker thread.
AgentOutcome run_agent_task(const AgentTask& task, Frontend& fe, const std::atomic<bool>& cancel);

// Whether an action an agent asks about may go ahead unasked: file changes and reads inside its `copy`, and the
// commands that would run unasked in the session itself.
bool agent_may(const json::Value& call, const std::string& copy, const std::string& cwd, ApprovalMode mode);
// The command an ACP tool call would run, or "".
std::string agent_command(const json::Value& call);
// The value of the session option of `category` ("model", "thought_level") that `wanted` means, and the option's id:
// an exact value, a name, or part of just one of them. False, with what there is in `error`, if none does.
bool agent_option(const json::Value& options, const std::string& category, const std::string& wanted, std::string& id,
                  std::string& value, std::string& error);

}  // namespace ax
