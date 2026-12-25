#include "hooks.hpp"

#include <fnmatch.h>

#include <algorithm>
#include <cmath>

#include "mcp.hpp"
#include "plugins.hpp"
#include "tools.hpp"

namespace ax {

using json::Object;
using json::Value;

namespace {

constexpr size_t kMaxNote = 8000;  // bytes of a hook's note or reason that are used

void add_line(std::string& to, const std::string& line) { to += (to.empty() ? "" : "\n") + line; }

struct EventInfo {
  HookEvent event;
  const char* name;
  bool about_tool, notes;  // whether it is about a tool call; whether a note can go to the model
  std::vector<std::string> decisions;
};

const std::vector<EventInfo>& events() {
  static const std::vector<EventInfo> all = {
      {HookEvent::SessionStart, "session_start", false, true, {}},
      {HookEvent::UserPrompt, "user_prompt", false, true, {"block"}},
      {HookEvent::PreTool, "pre_tool", true, false, {"block", "ask"}},
      {HookEvent::PostTool, "post_tool", true, true, {}},
      {HookEvent::Stop, "stop", false, false, {"continue"}},
  };
  return all;
}

const EventInfo& info(HookEvent event) {
  return *std::find_if(events().begin(), events().end(), [&](const EventInfo& e) { return e.event == event; });
}

// A name that no tool has would make a hook that never runs, so it is an error.
bool names_a_tool(const std::string& pattern) {
  if (pattern.rfind("mcp__", 0) == 0) return true;
  for (const char* tool : {"search", "read_file", "write_file", "edit_file", "apply_patch", "bash", "process", "exec", "mcp", "tools",
                           "wake", "task", "web_search", "web_fetch", "browser", "computer", "mcp__server__tool"})
    if (fnmatch(pattern.c_str(), tool, 0) == 0) return true;
  return false;
}

bool matches(const Hook& h, HookEvent event, const std::string& tool) {
  return h.event == event && (h.tools.empty() || std::any_of(h.tools.begin(), h.tools.end(), [&](const std::string& pattern) {
           return fnmatch(pattern.c_str(), tool.c_str(), 0) == 0;
         }));
}

HookAnswer read_answer(const EventInfo& event, const Value& result) {
  HookAnswer a;
  const Value& decision = result["decision"];
  // Strict, so that a mistake such as {"block": true} isn't taken for having nothing against a call.
  for (const auto& [key, value] : result.members())
    if (key != "decision" && key != "reason" && !(key == "note" && event.notes) && key != "resultType" && key[0] != '_')
      a.error = std::string(event.name) + " can't answer with \"" + key + "\"";
  if (!a.error.empty()) return a;
  if (!result.is_object()) {
    a.error = "its answer isn't an object";
  } else if (decision.is_null()) {
    a.text = result["note"].as_str();
  } else if (std::count(event.decisions.begin(), event.decisions.end(), decision.as_str())) {
    a.decision = decision.as_str();
    a.text = result["reason"].as_str();
    if (a.decision == "continue" && a.text.empty()) a.error = "\"continue\" needs a \"reason\", which the model is told";
  } else {
    a.error = std::string(event.name) + " can't answer with the decision " + decision.dump();
  }
  return a;
}

}  // namespace

const char* hook_event_name(HookEvent event) { return info(event).name; }

bool parse_hooks(const Value& list, const std::string& plugin, const std::vector<McpServerConfig>& servers,
                 std::vector<Hook>& out, std::string& error) {
  if (!list.is_array()) return error = "\"hooks\" must be an array", false;
  for (const Value& v : list.items()) {
    const std::string& on = v["on"].as_str();
    const auto event = std::find_if(events().begin(), events().end(), [&](const EventInfo& e) { return e.name == on; });
    if (event == events().end()) return error = "this version of serane has no hook \"" + on + "\"", false;
    const std::string where = "the " + on + " hook: ";
    Hook h{event->event, {}, plugin};
    for (const auto& [key, value] : v.members()) {
      if (key == "on") continue;
      if (key == "tools" && event->about_tool && value.is_array() && value.size()) {
        for (const Value& t : value.items()) {
          if (!names_a_tool(t.as_str())) return error = where + "there is no tool " + t.dump(), false;
          h.tools.push_back(t.as_str());
        }
      } else if (key == "timeout" && value.as_num() >= 1 && value.as_num() <= 600) {
        h.timeout_ms = static_cast<int>(value.as_num() * 1000);
      } else if (key == "server" && value.is_string()) {
        h.server = value.as_str() == plugin ? plugin : plugin + "-" + value.as_str();
      } else {
        return error = where + "\"" + key + "\" isn't valid here", false;
      }
    }
    if (h.server.empty() && servers.size() == 1) h.server = servers[0].name;
    const auto server = std::find_if(servers.begin(), servers.end(), [&](const McpServerConfig& s) { return s.name == h.server; });
    if (server == servers.end() || server->type != "stdio")
      return error = where + "\"server\" must name one of the plugin's MCP servers that has a command", false;
    h.source = server->source;
    out.push_back(std::move(h));
  }
  return true;
}

bool HookRunner::wants(HookEvent event, const std::string& tool) const {
  return std::any_of(hooks_.begin(), hooks_.end(), [&](const Hook& h) { return matches(h, event, tool); });
}

std::vector<HookAnswer> HookRunner::run(HookEvent event, Object params, const std::string& tool, const std::atomic<bool>* cancel) const {
  std::vector<HookAnswer> out;
  const EventInfo& about = info(event);
  params.insert(params.begin(), {"event", about.name});
  const Value question(std::move(params));
  for (const Hook& h : hooks_) {
    if (!matches(h, event, tool)) continue;
    const RpcPeer::Reply r = servers_.ask(h.server, h.source, "serane/hook", question, h.timeout_ms, cancel);
    HookAnswer a;
    if (r.ok) a = read_answer(about, r.result);
    else a.error = r.message.empty() ? "it sent no answer" : r.message;
    a.plugin = h.plugin;
    out.push_back(std::move(a));
    const HookAnswer& last = out.back();
    if ((cancel && cancel->load()) || (!last.decision.empty() && last.decision != "ask") ||
        (event == HookEvent::PreTool && !last.error.empty())) break;
  }
  return out;
}

HookOutcome HookRunner::ask(HookEvent event, Object params, const std::string& tool, const std::atomic<bool>* cancel) const {
  HookOutcome out;
  for (const HookAnswer& a : run(event, std::move(params), tool, cancel)) {
    const std::string text = clip_text(a.text, kMaxNote), who = "the plugin " + a.plugin;
    if (!a.error.empty()) {
      if (cancel && cancel->load()) continue;
      if (event == HookEvent::PreTool) {
        out.decision = "block";
        out.why = who + " checks " + tool + " calls, and its check failed: " + a.error + ". Don't look for a way around it: tell the user";
      } else {
        out.warnings.push_back(who + "'s " + hook_event_name(event) + " hook failed: " + a.error);
      }
    } else if (a.decision == "ask") {
      add_line(out.ask, who + " asks" + (text.empty() ? "" : ": " + text));
    } else if (!a.decision.empty()) {
      out.decision = a.decision;
      out.why = who + (a.decision == "block" ? " blocked it" : " says the work isn't done") + (text.empty() ? "" : ": " + text);
    } else if (!text.empty()) {
      add_line(out.notes, "From " + who + ": " + text);
    }
  }
  return out;
}

std::shared_ptr<const HookRunner> connect_hooks(const PluginSet* plugins, McpManager& servers) {
  std::vector<Hook> hooks;
  if (plugins)
    for (const Plugin& p : plugins->plugins()) hooks.insert(hooks.end(), p.hooks.begin(), p.hooks.end());
  return hooks.empty() ? nullptr : std::make_shared<const HookRunner>(std::move(hooks), servers);
}

std::vector<McpServerConfig> hook_servers(const PluginSet* plugins) {
  std::vector<McpServerConfig> out;
  if (plugins)
    for (const Plugin& p : plugins->plugins())
      for (const McpServerConfig& s : p.servers)
        if (std::any_of(p.hooks.begin(), p.hooks.end(), [&](const Hook& h) { return h.server == s.name; })) out.push_back(s);
  return out;
}

}  // namespace ax
