// Where the agent asks plugins' hooks, and what it does with their answers (see hooks.hpp).
#include "agent.hpp"
#include "agent_internal.hpp"
#include "hooks.hpp"
#include "tags.hpp"

namespace ax {
namespace {

using json::Array;
using json::Object;
using json::Value;

constexpr size_t kMaxOutput = 100000;  // bytes of a tool's result that a hook gets
constexpr int kMaxHolds = 5;           // how often in a turn hooks can have the model go on

void add_line(std::string& to, const std::string& line) { to += (to.empty() ? "" : "\n") + line; }

// The text blocks of a message or a result, one per line, without those that start with `skip`.
std::string text_blocks(const Array& blocks, const std::string& skip = "") {
  std::string out;
  for (const Value& block : blocks) {
    if (block["type"].as_str() != "text") continue;
    const std::string& text = block["text"].as_str();
    if (skip.empty() || !text.starts_with(skip)) add_line(out, text);
  }
  return out;
}

Object call_params(const std::string& name, const Value& input) { return {{"tool", name}, {"input", input}}; }

}  // namespace

// A child agent's calls are checked like any other. Its task isn't a message from the user, and it answers to the
// main agent, so it asks about nothing else.
bool Agent::hooked(HookEvent event, const std::string& tool) const {
  if (!cfg_.hooks) return false;
  if (cfg_.policy && event != HookEvent::PreTool && event != HookEvent::PostTool) return false;
  return cfg_.hooks->wants(event, tool);
}

HookOutcome Agent::ask_hooks(HookEvent event, Object params, const std::string& tool) {
  if (!hooked(event, tool)) return {};
  params.emplace_back("cwd", cfg_.cwd);
  if (cfg_.policy) params.emplace_back("role", cfg_.role);
  HookOutcome out = cfg_.hooks->ask(event, std::move(params), tool, cancel_);
  for (const std::string& warning : out.warnings) fe_->notice(Frontend::Level::Warn, visible(warning));
  return out;
}

std::string Agent::check_call(const std::string& name, const Value& input, std::string& ask) {
  HookOutcome out = ask_hooks(HookEvent::PreTool, call_params(name, input), name);
  if (cancel_->load()) return "the user interrupted.";
  hide_code(out.why);
  ask = std::move(out.ask);
  return out.why;
}

std::string Agent::notes_on_call(const std::string& name, const Value& input, const ToolResult& res) {
  Object params = call_params(name, input);
  const std::string output = res.content.is_array() ? text_blocks(res.content.items()) : res.text;
  params.emplace_back("output", clip_text(untagged(output), kMaxOutput));
  params.emplace_back("failed", res.is_error);
  return ask_hooks(HookEvent::PostTool, std::move(params), name).notes;
}

bool Agent::accept_message(const std::string& text, std::string& notes) {
  const HookOutcome out = ask_hooks(HookEvent::UserPrompt, {{"text", text}});
  if (cancel_->load()) return false;
  const bool blocked = out.decision == "block";
  if (blocked) fe_->notice(Frontend::Level::Warn, "Your message wasn't sent: " + visible(out.why));
  else if (!out.notes.empty()) add_line(notes, out.notes);
  return !blocked;
}

bool Agent::accept_prompt(const Array& content, std::string& notes) {
  if (woken_ || !hooked(HookEvent::UserPrompt)) return true;
  // What serane itself added to the message isn't the user's.
  return accept_message(text_blocks(content, std::string("<") + kNoteTag + " " + code_ + ">"), notes);
}

bool Agent::held_by_hooks(int& holds) {
  if (!hooked(HookEvent::Stop)) return false;
  const HookOutcome out = ask_hooks(HookEvent::Stop, {{"reply", untagged(last_reply())}, {"continued", holds}});
  if (out.decision != "continue" || cancel_->load()) return false;
  const bool held = holds < kMaxHolds;
  if (held) {
    ++holds;
    fe_->notice(Frontend::Level::Info, "going on: " + visible(out.why));
    go_on(out.why + "\nGo on with that. If it can't be done, say why.");
  } else {
    fe_->notice(Frontend::Level::Warn, "stopping anyway, after going on " + std::to_string(holds) + " times: " + visible(out.why));
  }
  return held;
}

}  // namespace ax
