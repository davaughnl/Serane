#include "hooks.hpp"

#include <fnmatch.h>

#include <algorithm>

#include "mcp.hpp"
#include "plugins.hpp"
#include "tools.hpp"

namespace ax {

using json::Object;
using json::Value;

namespace {

constexpr size_t kMaxNote = 8000;  // bytes of a hook's note or reason that are used

struct Event {
  HookEvent event;
  const char* name;
  bool about_tool;  // about a tool call
  bool notes;       // a note can go to the model
  const char* decisions[2];
};

// In the order of HookEvent.
constexpr Event kEvents[] = {
    {HookEvent::SessionStart, "session_start", false, true, {}},
    {HookEvent::UserPrompt, "user_prompt", false, true, {"block"}},
    {HookEvent::PreTool, "pre_tool", true, false, {"block", "ask"}},
    {HookEvent::PostTool, "post_tool", true, true, {}},
    {HookEvent::Stop, "stop", false, false, {"continue"}},
};

const Event& about(HookEvent event) { return kEvents[static_cast<size_t>(event)]; }

bool glob(const std::string& pattern, const char* name) { return fnmatch(pattern.c_str(), name, 0) == 0; }

// A name that no tool has would make a hook that never runs, so it is an error.
bool names_a_tool(const std::string& pattern) {
  if (pattern.rfind("mcp__", 0) == 0) return true;
  constexpr const char* tools[] = {"search", "read_file", "write_file", "edit_file",  "apply_patch",
                                   "bash",   "process",   "exec",       "mcp",        "tools",
                                   "wake",   "task",      "web_search", "web_fetch",  "browser",
                                   "computer", "mcp__server__tool"};
  return std::any_of(std::begin(tools), std::end(tools), [&](const char* tool) { return glob(pattern, tool); });
}

bool matches(const Hook& hook, HookEvent event, const std::string& tool) {
  return hook.event == event && (hook.tools.empty() || std::any_of(hook.tools.begin(), hook.tools.end(), [&](const std::string& p) {
           return glob(p, tool.c_str());
         }));
}

HookAnswer read_answer(const Event& event, const Value& result) {
  HookAnswer answer;
  // Strict, so that a mistake such as {"block": true} isn't taken for having nothing against a call.
  for (const auto& [key, value] : result.members())
    if (key != "decision" && key != "reason" && !(key == "note" && event.notes) && key != "resultType" && key[0] != '_') {
      answer.error = std::string(event.name) + " can't answer with \"" + key + "\"";
    }
  if (!answer.error.empty()) return answer;
  const Value& decision = result["decision"];
  const auto allowed = [&](const char* d) { return d && decision.as_str() == d; };
  if (!result.is_object()) {
    answer.error = "its answer isn't an object";
  } else if (decision.is_null()) {
    answer.text = result["note"].as_str();
  } else if (std::any_of(std::begin(event.decisions), std::end(event.decisions), allowed)) {
    answer.decision = decision.as_str();
    answer.text = result["reason"].as_str();
    if (answer.decision == "continue" && answer.text.empty())
      answer.error = "\"continue\" needs a \"reason\", which the model is told";
  } else {
    answer.error = std::string(event.name) + " can't answer with the decision " + decision.dump();
  }
  return answer;
}

// One entry of "hooks". "" or what is wrong with it.
std::string parse_hook(const Value& entry, const std::string& plugin, const std::vector<McpServerConfig>& servers, Hook& hook) {
  const std::string& on = entry["on"].as_str();
  const auto event = std::find_if(std::begin(kEvents), std::end(kEvents), [&](const Event& e) { return e.name == on; });
  if (event == std::end(kEvents)) return "this version of serane has no hook \"" + on + "\"";
  const std::string where = "the " + on + " hook: ";
  hook = {event->event, {}, plugin};
  for (const auto& [key, value] : entry.members()) {
    if (key == "on") continue;
    if (key == "tools" && event->about_tool && value.is_array() && value.size()) {
      for (const Value& tool : value.items()) {
        if (!names_a_tool(tool.as_str())) return where + "there is no tool " + tool.dump();
        hook.tools.push_back(tool.as_str());
      }
    } else if (key == "timeout" && value.as_num() >= 1 && value.as_num() <= 600) {
      hook.timeout_ms = static_cast<int>(value.as_num() * 1000);
    } else if (key == "server" && value.is_string()) {
      hook.server = value.as_str() == plugin ? plugin : plugin + "-" + value.as_str();
    } else {
      return where + "\"" + key + "\" isn't valid here";
    }
  }
  if (hook.server.empty() && servers.size() == 1) hook.server = servers[0].name;
  const auto server = std::find_if(servers.begin(), servers.end(), [&](const McpServerConfig& s) { return s.name == hook.server; });
  if (server == servers.end() || server->type != "stdio")
    return where + "\"server\" must name one of the plugin's MCP servers that has a command";
  hook.source = server->source;
  return "";
}

}  // namespace

const char* hook_event_name(HookEvent event) { return about(event).name; }

bool parse_hooks(const Value& list, const std::string& plugin, const std::vector<McpServerConfig>& servers,
                 std::vector<Hook>& out, std::string& error) {
  if (!list.is_array()) {
    error = "\"hooks\" must be an array";
    return false;
  }
  for (const Value& entry : list.items()) {
    Hook hook;
    if (std::string problem = parse_hook(entry, plugin, servers, hook); !problem.empty()) {
      error = std::move(problem);
      return false;
    }
    out.push_back(std::move(hook));
  }
  return true;
}

bool HookRunner::wants(HookEvent event, const std::string& tool) const {
  return std::any_of(hooks_.begin(), hooks_.end(), [&](const Hook& h) { return matches(h, event, tool); });
}

std::vector<HookAnswer> HookRunner::run(HookEvent event, Object params, const std::string& tool,
                                        const std::atomic<bool>* cancel) const {
  std::vector<HookAnswer> answers;
  params.insert(params.begin(), {"event", about(event).name});
  const Value question(std::move(params));
  for (const Hook& hook : hooks_) {
    if (!matches(hook, event, tool)) continue;
    const RpcPeer::Reply reply = servers_.ask(hook.server, hook.source, "serane/hook", question, hook.timeout_ms, cancel);
    HookAnswer answer;
    if (reply.ok) answer = read_answer(about(event), reply.result);
    else answer.error = reply.message.empty() ? "it sent no answer" : reply.message;
    answer.plugin = hook.plugin;
    const bool settled = (!answer.decision.empty() && answer.decision != "ask") ||
                         (event == HookEvent::PreTool && !answer.error.empty());
    answers.push_back(std::move(answer));
    if (settled || (cancel && cancel->load())) break;
  }
  return answers;
}

HookOutcome HookRunner::ask(HookEvent event, Object params, const std::string& tool, const std::atomic<bool>* cancel) const {
  HookOutcome outcome;
  const auto add_line = [](std::string& to, const std::string& line) { to += (to.empty() ? "" : "\n") + line; };
  for (const HookAnswer& answer : run(event, std::move(params), tool, cancel)) {
    const std::string text = clip_text(answer.text, kMaxNote), who = "the plugin " + answer.plugin;
    const std::string because = text.empty() ? "" : ": " + text;
    if (!answer.error.empty()) {
      if (cancel && cancel->load()) continue;
      if (event == HookEvent::PreTool) {
        outcome.decision = "block";
        outcome.why = who + " checks " + tool + " calls, and its check failed: " + answer.error +
                      ". Don't look for a way around it: tell the user";
      } else {
        outcome.warnings.push_back(who + "'s " + hook_event_name(event) + " hook failed: " + answer.error);
      }
    } else if (answer.decision == "ask") {
      add_line(outcome.ask, who + " asks" + because);
    } else if (!answer.decision.empty()) {
      outcome.decision = answer.decision;
      outcome.why = who + (answer.decision == "block" ? " blocked it" : " says the work isn't done") + because;
    } else if (!text.empty()) {
      add_line(outcome.notes, "From " + who + ": " + text);
    }
  }
  return outcome;
}

std::shared_ptr<const HookRunner> connect_hooks(const PluginSet* plugins, McpManager& servers) {
  std::vector<Hook> hooks;
  if (plugins)
    for (const Plugin& p : plugins->plugins()) hooks.insert(hooks.end(), p.hooks.begin(), p.hooks.end());
  return hooks.empty() ? nullptr : std::make_shared<const HookRunner>(std::move(hooks), servers);
}

std::vector<McpServerConfig> hook_servers(const PluginSet* plugins) {
  std::vector<McpServerConfig> out;
  if (!plugins) return out;
  for (const Plugin& p : plugins->plugins())
    for (const McpServerConfig& s : p.servers)
      if (std::any_of(p.hooks.begin(), p.hooks.end(), [&](const Hook& h) { return h.server == s.name; })) out.push_back(s);
  return out;
}

}  // namespace ax
