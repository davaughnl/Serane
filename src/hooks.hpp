// Hooks: what a plugin's own server is asked while serane works (see docs/plugins.md). plugin.json says which
// events it wants. The question is a `serane/hook` request on the connection its MCP server already has, so
// nothing is started for each event. A hook can stop something, have the user asked about it, or tell the model
// something. It can't approve anything.
#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "json.hpp"

namespace ax {

class McpManager;
class PluginSet;
struct McpServerConfig;

enum class HookEvent {
  SessionStart,  // the model has none of the conversation yet, or lost it to compaction. Can add a note
  UserPrompt,    // the user sent a message. Can block it, or add a note
  PreTool,       // before a tool call. Can block it, or have the user asked. If the hook fails, the call isn't run
  PostTool,      // after a tool call. Can add a note
  Stop,          // the model is done. Can have it go on
};
const char* hook_event_name(HookEvent event);

struct Hook {
  HookEvent event = HookEvent::PreTool;
  std::vector<std::string> tools;  // names or patterns with *, for the tool events; empty for every tool
  std::string plugin;
  std::string server, source;  // which MCP server answers, and the file that defines it
  int timeout_ms = 30000;
};

// Reads "hooks" from a plugin.json. `servers` are the plugin's. False if anything is wrong: a hook may be there
// to stop something, so it must not be quietly left out.
bool parse_hooks(const json::Value& list, const std::string& plugin, const std::vector<McpServerConfig>& servers,
                 std::vector<Hook>& out, std::string& error);

struct HookAnswer {
  std::string plugin;
  std::string decision;  // "", or one the event has: "block", "ask" or "continue"
  std::string text;      // the reason for the decision, or else a note for the model
  std::string error;     // why there is no answer
};

// What the answers of all hooks come to.
struct HookOutcome {
  std::string decision, why;          // "block" or "continue", and the reason
  std::string ask;                    // why the user should be asked, or ""
  std::string notes;                  // for the model
  std::vector<std::string> warnings;  // hooks that failed, other than pre_tool ones, which block
};

// Asks the hooks. Any thread may use it, since child agents share it.
class HookRunner {
 public:
  // `servers` must outlive it.
  HookRunner(std::vector<Hook> hooks, McpManager& servers) : hooks_(std::move(hooks)), servers_(servers) {}
  bool wants(HookEvent event, const std::string& tool = "") const;
  HookOutcome ask(HookEvent event, json::Object params, const std::string& tool, const std::atomic<bool>* cancel) const;
  // Asks every hook for this event, in order, up to one that settles it.
  std::vector<HookAnswer> run(HookEvent event, json::Object params, const std::string& tool,
                              const std::atomic<bool>* cancel) const;

 private:
  std::vector<Hook> hooks_;
  McpManager& servers_;
};

// The hooks of these plugins, answered by servers that `servers` has started. Null if there are none.
std::shared_ptr<const HookRunner> connect_hooks(const PluginSet* plugins, McpManager& servers);
// The servers that answer hooks. They run even with --no-mcp, which mustn't switch off a plugin's checks.
std::vector<McpServerConfig> hook_servers(const PluginSet* plugins);

}  // namespace ax
