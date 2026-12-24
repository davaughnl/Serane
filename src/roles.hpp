// Team mode: roles, which provider and model (or other agent) fills each, and what each may use (see docs/subagents.md).
// Off unless --team, PIKACHU_TEAM=on or "enabled": true in a team.json turns it on.
#pragma once

#include <optional>
#include <set>
#include <string>
#include <vector>

#include "json.hpp"

namespace ax {

struct Config;
struct AcpAgentSpec;

struct Role {
  std::string name;
  std::string description;
  std::string provider, model, effort;  // "" inherits the orchestrator's
  // Another agent (see acp_agents) that does this role's tasks, with its own sign-in, model and tools. "" for a
  // pikachu child agent. model and effort are then the agent's names for them, and "" is its own choice.
  std::string agent;
  bool edits = false;                   // with `agent`: whether its tasks may be given files to change
  std::vector<std::string> tools;       // allowlist; empty for the orchestrator and with `agent`
  std::string instructions;             // added to each child's brief
  int max_turns = 0;                    // model requests per child; 0 for the default
  std::string source;                   // "built-in", or the team.json it came from
};

struct TeamConfig {
  std::optional<bool> enabled;  // as the files say; the switch decides (see team_enabled)
  int max_parallel = 4;         // children running at once
  std::vector<Role> roles;      // orchestrator and worker first, then the user's, by name
  std::vector<std::string> files;  // the team.json files that were read
  const Role* find(const std::string& name) const;
};

constexpr int kMaxParallel = 8;
constexpr int kDefaultChildTurns = 40;
// Tools a child may be given. Children never get task, wake, process or MCP tools.
const std::set<std::string>& child_tools();
bool writes(const Role& role);  // whether its tasks may change files

// The two built-in roles.
TeamConfig builtin_team();
// Adds one team.json to `team`. A role in it replaces a same-named one as a whole. `dir` is the folder
// instructionsFile paths are relative to. False, with the file and field in `error`, if anything is invalid.
bool merge_team_file(TeamConfig& team, const json::Value& file, const std::string& path, const std::string& dir,
                     std::string& error);
// ~/.pikachu/team.json (or $PIKACHU_TEAM_FILE), then ./.pikachu/team.json if `project_ok`. `skipped` names a project file
// that exists but was left out.
bool load_team(const std::string& cwd, bool project_ok, TeamConfig& team, std::string& skipped, std::string& error);
std::string project_team_file(const std::string& cwd);

// Whether team mode is on: `flag` (--team / --no-team) if set, else $PIKACHU_TEAM, else the files. False with
// `error` if PIKACHU_TEAM has another value.
bool team_enabled(std::optional<bool> flag, const TeamConfig& team, bool& on, std::string& error);

// The orchestrator's provider and model for the main session: -p / -m win, then the orchestrator role.
void orchestrator_choice(const TeamConfig& team, std::string& provider, std::string& model, std::string& effort,
                         bool effort_set);

// The Config a child in `role` runs with: `base` with the role's (then the task's) provider, model and
// effort. False if the provider isn't known or isn't signed in.
bool child_config(const Config& base, const Role& role, const std::string& provider, const std::string& model,
                  const std::string& effort, Config& out, std::string& error);
// The other agent `id` as a task would start it. False if there is no such agent, or the user doesn't have it.
bool child_agent(const std::string& id, AcpAgentSpec& out, std::string& error);
// Where a role's tasks run, for the orchestrator and the user: "your model", "deepseek/deepseek-flash", "Claude Code".
std::string role_runs_on(const Role& role);
// The ids of the agents installed here. They may still need signing in to.
std::vector<std::string> ready_agents();

// Checks every role's provider or agent before a conversation starts, so a bad one is found early.
bool check_team(const TeamConfig& team, const Config& base, std::string& error);

// Whether a role's provider or agent can be used now, and why not.
bool role_ready(const Role& role, const Config& base, std::string& error);
// Takes roles that aren't ready off the team (a worker does its tasks on the lead's model instead), and says which.
std::vector<std::string> drop_unready(TeamConfig& team, const Config& base);

// One line per role, for `pikachu team` and /team. Each says whether its provider is ready.
std::vector<std::string> team_lines(const TeamConfig& team, const Config& base);

}  // namespace ax
