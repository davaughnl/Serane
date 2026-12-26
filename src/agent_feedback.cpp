#include "agent.hpp"
#include "agent_internal.hpp"
#include "calls.hpp"
#include "mcp.hpp"
#include "plugins.hpp"
#include "read_batch.hpp"
#include "tags.hpp"

namespace ax {
using json::Value;
using json::Object;
using json::Array;

namespace {

// What feedback_.after() says about a call, kept apart from `res` so it can't be taken for the tool's own output.
ToolResult empty_copy(const ToolResult& res) {
  ToolResult notes = res;
  notes.text.clear();
  notes.content = Value();
  return notes;
}

}  // namespace

ToolResult Agent::execute(const std::string& name, const Value& input, bool back_to_back, const ToolTraits& traits,
                          ReadBatch& batch, size_t index, const std::string& call_id) {
  if (name == "task") return run_tasks(input);
  if (name == "wake") return run_wake(input);
  if (is_builtin_tool(name)) return run_builtin(name, input, back_to_back, batch, index, call_id);
  if (is_web_tool(name)) {
    ToolResult res;
    if (auto early = batch.take(index)) res = std::move(*early);
    else res = run_tool(name, input, ToolContext{cfg_.cwd, cancel_});
    if (!res.is_error) web_links_.learn(res.text);
    hide_code(res.text);
    shorten(res);
    return res;
  }
  if (name == "tools") return describe_tool(input["tool"].as_str());  // calls were unwrapped to the real tool before this
  if (name == "mcp") {
    ToolResult res = find_mcp(input);
    hide_code(res.text);
    return res;
  }
  if (is_automation(name) || (mcp_ && mcp_->has_tool(name))) return run_external(name, input, traits);
  return {"unknown tool: " + name, true, Value()};
}

ToolResult Agent::run_wake(const Value& input) {
  if (!wakes_) return {"Not run: wakes are only available in an interactive serane session.", true, Value()};
  if (const Value* id = input.find("process"); id && id->is_number() && !input["list"].as_bool() && !input.find("cancel") &&
                                               !processes_.running(static_cast<int>(id->as_num())))
    return {"Not set: process " + std::to_string(static_cast<long long>(id->as_num())) +
                " isn't running. You are told when a background process ends.", true, Value()};
  std::string why;
  const bool files = !input["files"].as_str().empty() && feedback_.ensure_watcher(why);
  ToolResult res = wakes_->handle(input, files, why);
  fe_->notice(Frontend::Level::Info, untagged(res.text));
  return res;
}

ToolResult Agent::run_builtin(const std::string& name, const Value& input, bool back_to_back, ReadBatch& batch,
                              size_t index, const std::string& call_id) {
  if (std::string no = refuse(name, input); !no.empty()) return {no, true, Value()};
  ToolContext ctx{cfg_.cwd, cancel_, &processes_, fe_->send_now(), {}, cfg_.feedback, cfg_.tool_previews};
  if (name == "write_file" || name == "apply_patch")
    ctx.before_replace = [this, name, input] { return feedback_.refuse_write(name, input); };
  if (name == "bash") {
    ctx.on_output = [fe = fe_, call_id](std::string_view text) { fe->tool_output(call_id, text); };
    if (mcp_on_demand_ && mcp_ && !mcp_->empty())
      ctx.on_call = [this](const Value& call) { return call_from_command(call); };
  }
  auto run = [&] {
    if (auto cached = batch.take(index)) return std::move(*cached);
    return run_tool(name, input, ctx);
  };
  // Logs grow all the time, so don't report them as files that changed.
  const std::string logs = processes_.log_dir();
  if (name == "read_file" && !logs.empty() && tool_path(ctx, name, input).starts_with(logs + "/")) {
    ToolResult res = run();
    hide_code(res.text);
    return res;
  }
  feedback_.before(name, input, cfg_.feedback, back_to_back, false, cancel_);
  ToolResult res = run();
  ToolResult notes = empty_copy(res);
  feedback_.after(name, input, notes, cancel_, cfg_.feedback, true);
  // Lines the model already has: send only serane's word for that, not the lines as well.
  if (feedback_.repeated()) res.text.clear();
  hide_code(res.text);
  if (const size_t start = notes.text.find_first_not_of('\n'); start != std::string::npos) {
    std::string note = tagged(kNoteTag, notes.text.substr(start));
    if (res.text.empty() && !res.content.is_array()) res.text = std::move(note);
    else append_note(res, note);
  }
  if (cfg_.instructions && !res.is_error)
    if (std::string text = report(instructions_.for_tool(name, input)); !text.empty()) append_note(res, text);
  return res;
}

// The definition of an on-demand tool.
ToolResult Agent::describe_tool(const std::string& tool) {
  // In exec-primary mode search, read_file and bash aren't native, so look through the core ones too.
  for (const Value& definitions : {lazy_tool_definitions(), tool_definitions(), Value(web_tool_definitions())})
    for (const Value& t : definitions.items())
      if (t["name"].as_str() == tool) return {t.dump(), false, Value()};
  return {"There is no on-demand tool " + tool + ".", true, Value()};
}

// Automation (browser, computer) and MCP tools.
ToolResult Agent::run_external(const std::string& name, const Value& input, const ToolTraits& traits) {
  const bool automation = is_automation(name);
  feedback_.before(name, input, cfg_.feedback, false, traits.may_change, cancel_);
  ToolResult res = automation ? automation_.at(name)->call(name, input, *cancel_) : mcp_->call(name, input, *cancel_);
  if (automation && (cancel_->load() || res.text.starts_with("MCP error")))
    stop_automation();  // terminate outstanding actions and obtain fresh references next turn
  ToolResult notes = empty_copy(res);
  feedback_.after(name, input, notes, cancel_, cfg_.feedback, true);
  hide_code(res.text);
  if (res.content.is_array())
    for (Value& b : res.content.items_mut())
      if (Value* text = b.find("text"); text && text->is_string()) hide_code(text->str_mut());
  shorten(res);
  if (!notes.text.empty()) append_note(res, tagged(kNoteTag, notes.text));
  return res;
}

std::string Agent::process_news(bool flush_checks) {
  std::string news = processes_.news();
  if (cfg_.feedback && !news.empty()) {
    const auto changes = feedback_.poll(cancel_);
    if (!changes.empty()) news += "\n" + changes;
    if (flush_checks) {
      const auto checks = feedback_.flush(cancel_);
      if (!checks.empty()) news += "\n" + checks;
    }
  }
  const auto events = processes_.take_verification();
  if (cfg_.feedback) feedback_.verification(events);
  return news;
}

std::vector<std::string> Agent::deliver(Boundary at) {
  std::vector<std::string> out;
  auto add = [&out](std::string text) {
    if (!text.empty()) out.push_back(std::move(text));
  };
  if (at == Boundary::ToolResult || at == Boundary::LastToolResult) {
    add(tagged(kNoteTag, process_news()));
    if (cfg_.feedback && at == Boundary::LastToolResult) add(tagged(kNoteTag, feedback_.flush(cancel_)));
    save_feedback();
    add(mcp_news());
    return out;
  }
  std::string news = process_news(true);
  if (at == Boundary::TurnStart) {
    if (!undone_.empty()) news = undone_note() + (news.empty() ? "" : "\n\n") + news;
    undone_.clear();
    if (!resume_note_.empty()) news = resume_note_ + (news.empty() ? "" : "\n\n") + news;
    resume_note_.clear();
  }
  const std::string tools = mcp_news();
  if (cfg_.instructions) add(report(instructions_.start()));
  // A child agent only gets its task: whoever delegates can name a skill's file in it.
  if (std::exchange(plugins_due_, false) && !cfg_.policy) {
    if (cfg_.plugins) add(tagged(kNoteTag, cfg_.plugins->skill_catalog()));
    const char* reason = at == Boundary::Compaction || starts_with_summary() ? "compact" : resumed_ ? "resume" : "start";
    add(tagged(kNoteTag, ask_hooks(HookEvent::SessionStart, {{"reason", reason}}).notes));
  }
  add(tools);
  add(tagged(kNoteTag, news));
  return out;
}

void Agent::save_feedback() {
  if (!cfg_.feedback) return;
  Value state = feedback_.save();
  const std::string serialized = state.dump();
  if (serialized == saved_feedback_) return;
  saved_feedback_ = serialized;
  save(Value(Object{{"type", "feedback"}, {"state", std::move(state)}}));
}

void Agent::append_feedback_state() {
  if (!feedback_pending_ || !cfg_.feedback || messages_.empty() || messages_.back()["role"].as_str() != "user") return;
  feedback_pending_ = false;
  const std::string summary = feedback_.summary();
  if (summary.empty()) return;
  Value message = messages_.back();
  message.find("content")->items_mut().push_back(Value(Object{{"type", "text"}, {"text", tagged(kNoteTag, summary)}}));
  change(messages_.size() - 1, 1, {std::move(message)});
  save_feedback();
}

}  // namespace ax
