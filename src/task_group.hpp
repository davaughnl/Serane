// The `task` tool: the orchestrator runs a group of child agents in parallel and gets their reports
// (stage 1 of docs/subagents.md: `run` blocks until every child has finished).
#pragma once

#include <atomic>
#include <set>
#include <string>
#include <vector>

#include "json.hpp"
#include "roles.hpp"
#include "tools.hpp"

namespace ax {

struct Config;
class Frontend;
struct Usage;

// What a child agent may do. Checked before every tool call, whatever approvals say, even with --yolo.
struct ToolPolicy {
  std::string task;                // the task's id, for messages
  std::set<std::string> tools;     // the tools it is offered
  std::vector<std::string> files;  // canonical absolute paths it may write (a folder covers what is in it)
  // Why this call must not run, or "".
  std::string refuse(const std::string& name, const json::Value& input, const std::string& cwd) const;
};

struct TaskSpec {
  std::string id, title, role, prompt, provider, agent, model, effort;
  std::vector<std::string> files;  // canonical absolute
  std::vector<std::string> shown;  // as the model gave them
};

struct TaskRequest {
  std::string title, contract;
  std::vector<TaskSpec> tasks;
};

constexpr size_t kMaxTasks = 8;
constexpr size_t kMaxPrompt = 20000;   // bytes, for a task's prompt and for the contract
constexpr size_t kMaxReport = 6000;    // bytes of one child's report that the orchestrator gets
constexpr size_t kMaxReports = 30000;  // of all of them together

// The tool definition, listing the roles; fixed for a conversation.
json::Value task_tool_definition(const TeamConfig& team);
// Checks a call before any child starts: ids, roles, prompts, and that write scopes are inside `cwd` and don't overlap.
bool parse_task_request(const json::Value& input, const TeamConfig& team, const std::string& cwd, TaskRequest& out,
                        std::string& error);
// The other agent that does this task, or "" for a pikachu child agent: the task's choice, then its role's.
std::string task_agent(const TaskSpec& task, const Role& role);
// The first message a child gets. `external`: it is another agent, in a private copy of the project.
std::string task_brief(const TaskRequest& request, const TaskSpec& task, const Role& role, bool external = false);

// Runs the group and waits for it. Child agents run on worker threads; everything they need from `fe`
// (approvals, progress) happens on the calling thread. `used` gets what the children used.
ToolResult run_task_group(const TaskRequest& request, const TeamConfig& team, const Config& orchestrator, Frontend& fe,
                          const std::atomic<bool>& cancel, Usage& used);

}  // namespace ax
