// Where the agent asks plugins' hooks, and what it does with their answers (see hooks.hpp).
#include "agent.hpp"
#include "agent_internal.hpp"
#include "hooks.hpp"
#include "tags.hpp"

namespace ax {

using json::Array;
using json::Object;
using json::Value;

namespace {

constexpr size_t kMaxNote = 8000;     // bytes of a hook's note or reason that the model gets
constexpr size_t kMaxOutput = 100000;  // bytes of a tool's result that a hook gets
constexpr int kMaxHolds = 5;          // how often in a turn hooks can have the model go on

void add_line(std::string& to, const std::string& line) { to += (to.empty() ? "" : "\n") + line; }

std::string plain(const ToolResult& res) {
  if (!res.content.is_array()) return res.text;
  std::string out;
  for (const Value& b : res.content.items())
    if (b["type"].as_str() == "text") add_line(out, b["text"].as_str());
  return out;
}

}  // namespace

bool Agent::hooked(HookEvent event, const std::string& tool) const {
  // A child agent's calls are checked like any other. Its task isn't a message from the user, and it answers to the main agent.
  const bool about_tool = event == HookEvent::PreTool || event == HookEvent::PostTool;
  return cfg_.hooks && (about_tool || !cfg_.policy) && cfg_.hooks->wants(event, tool);
}

Agent::HookOutcome Agent::ask_hooks(HookEvent event, Object params, const std::string& tool) {
  HookOutcome out;
  if (!hooked(event, tool)) return out;
  params.emplace_back("cwd", cfg_.cwd);
  if (cfg_.policy) params.emplace_back("role", cfg_.role);
  for (HookAnswer& a : cfg_.hooks->run(event, std::move(params), tool, cancel_)) {
    const std::string text = clip_text(a.text, kMaxNote), who = "the plugin " + a.plugin;
    if (!a.error.empty()) {
      if (cancel_->load()) continue;
      if (event == HookEvent::PreTool) {
        out.decision = "block";
        out.why = who + " checks " + tool + " calls, and its check failed: " + a.error + ". Don't look for a way around it: tell the user";
      } else {
        fe_->notice(Frontend::Level::Warn, who + "'s " + hook_event_name(event) + " hook failed: " + visible(a.error));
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

std::string Agent::check_call(const std::string& name, const Value& input, std::string& ask) {
  HookOutcome out = ask_hooks(HookEvent::PreTool, {{"tool", name}, {"input", input}}, name);
  if (cancel_->load()) return "the user interrupted.";
  hide_code(out.why);
  ask = std::move(out.ask);
  return out.why;
}

std::string Agent::notes_on_call(const std::string& name, const Value& input, const ToolResult& res) {
  return ask_hooks(HookEvent::PostTool, {{"tool", name}, {"input", input}, {"output", clip_text(untagged(plain(res)), kMaxOutput)},
                                         {"failed", res.is_error}}, name).notes;
}

bool Agent::accept_message(const std::string& text, std::string& notes) {
  const HookOutcome out = ask_hooks(HookEvent::UserPrompt, {{"text", text}});
  if (cancel_->load()) return false;
  if (out.decision == "block") {
    fe_->notice(Frontend::Level::Warn, "Your message wasn't sent: " + visible(out.why));
    return false;
  }
  if (!out.notes.empty()) add_line(notes, out.notes);
  return true;
}

bool Agent::accept_prompt(const Array& content, std::string& notes) {
  if (woken_ || !hooked(HookEvent::UserPrompt)) return true;
  const std::string mine = std::string("<") + kNoteTag + " " + code_ + ">";
  std::string text;
  for (const Value& b : content)
    if (b["type"].as_str() == "text" && b["text"].as_str().rfind(mine, 0) != 0) add_line(text, b["text"].as_str());
  return accept_message(text, notes);
}

bool Agent::held_by_hooks(int& holds) {
  if (!hooked(HookEvent::Stop)) return false;
  const HookOutcome out = ask_hooks(HookEvent::Stop, {{"reply", untagged(last_reply())}, {"continued", holds}});
  if (out.decision != "continue" || cancel_->load()) return false;
  if (holds == kMaxHolds) {
    fe_->notice(Frontend::Level::Warn, "stopping anyway, after going on " + std::to_string(holds) + " times: " + visible(out.why));
    return false;
  }
  ++holds;
  fe_->notice(Frontend::Level::Info, "going on: " + visible(out.why));
  go_on(out.why + "\nGo on with that. If it can't be done, say why.");
  return true;
}

}  // namespace ax
