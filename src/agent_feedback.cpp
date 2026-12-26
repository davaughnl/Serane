#include "agent.hpp"
#include "agent_internal.hpp"
#include "calls.hpp"
#include "mcp.hpp"
#include "plugins.hpp"
#include "read_batch.hpp"
#include "tags.hpp"

#include <string>
#include <utility>
#include <vector>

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

bool only_sets_process_wake(const Value& input) {
  const Value* id = input.find("process");
  return id && id->is_number() && !input["list"].as_bool() && !input.find("cancel");
}

// A note goes after the output, or stands in for it when there is none.
void attach_note(ToolResult& res, std::string note) {
  if (res.text.empty() && !res.content.is_array()) res.text = std::move(note);
  else append_note(res, note);
}

ToolResult failed(std::string why) { return {std::move(why), true, Value()}; }

// Whether `path` is in the folder `dir`, if there is one.
bool under(const std::string& path, const std::string& dir) { return !dir.empty() && path.starts_with(dir + "/"); }

void add_section(std::string& to, const std::string& section) {
  if (!section.empty()) to += "\n" + section;
}

// The notes that there are, in the order given.
class Notes {
 public:
  void add(std::string text) {
    if (!text.empty()) list_.push_back(std::move(text));
  }
  std::vector<std::string> take() { return std::move(list_); }

 private:
  std::vector<std::string> list_;
};

// Puts a note kept for this turn ahead of the news.
void lead_with(std::string& news, std::string& kept) {
  if (kept.empty()) return;
  news = kept + (news.empty() ? "" : "\n\n") + news;
  kept.clear();
}

// Every tool that describe_tool() can look up. In exec-primary mode search, read_file and bash aren't native, so
// look through the core ones too.
const Value* find_definition(const std::vector<Value>& lists, const std::string& tool) {
  for (const Value& definitions : lists)
    for (const Value& t : definitions.items())
      if (t["name"].as_str() == tool) return &t;
  return nullptr;
}

}  // namespace

ToolResult Agent::execute(const std::string& name, const Value& input, bool back_to_back, const ToolTraits& traits,
                          ReadBatch& batch, size_t index, const std::string& call_id) {
  if (name == "task") return run_tasks(input);
  if (name == "wake") return run_wake(input);
  if (is_builtin_tool(name)) return run_builtin(name, input, back_to_back, batch, index, call_id);
  if (name == "tools") return describe_tool(input["tool"].as_str());  // calls were unwrapped to the real tool before this
  const bool web = is_web_tool(name);
  if (!web && name != "mcp") {
    if (is_automation(name) || (mcp_ && mcp_->has_tool(name))) return run_external(name, input, traits);
    return failed("unknown tool: " + name);
  }
  const auto fetch = [&] {
    auto early = batch.take(index);
    ToolResult got = early ? std::move(*early) : run_tool(name, input, ToolContext{cfg_.cwd, cancel_});
    if (!got.is_error) web_links_.learn(got.text);
    return got;
  };
  ToolResult res = web ? fetch() : find_mcp(input);
  hide_code(res.text);
  if (web) shorten(res);
  return res;
}

ToolResult Agent::run_wake(const Value& input) {
  if (!wakes_) return failed("Not run: wakes are only available in an interactive serane session.");
  if (only_sets_process_wake(input)) {
    const double id = input["process"].as_num();
    if (!processes_.running(static_cast<int>(id)))
      return failed("Not set: process " + std::to_string(static_cast<long long>(id)) +
                    " isn't running. You are told when a background process ends.");
  }
  std::string why;
  const bool files = !input["files"].as_str().empty() && feedback_.ensure_watcher(why);
  ToolResult res = wakes_->handle(input, files, why);
  fe_->notice(Frontend::Level::Info, untagged(res.text));
  return res;
}

ToolResult Agent::run_builtin(const std::string& name, const Value& input, bool back_to_back, ReadBatch& batch,
                              size_t index, const std::string& call_id) {
  if (std::string no = refuse(name, input); !no.empty()) return failed(std::move(no));
  ToolContext ctx{cfg_.cwd, cancel_, &processes_, fe_->send_now(), {}, cfg_.feedback, cfg_.tool_previews};
  if (name == "write_file" || name == "apply_patch")
    ctx.before_replace = [this, name, input] { return feedback_.refuse_write(name, input); };
  if (name == "bash") {
    ctx.on_output = [fe = fe_, call_id](std::string_view text) { fe->tool_output(call_id, text); };
    if (mcp_on_demand_ && mcp_ && !mcp_->empty())
      ctx.on_call = [this](const Value& call) { return call_from_command(call); };
  }
  const auto run = [&] {
    if (auto cached = batch.take(index)) return std::move(*cached);
    return run_tool(name, input, ctx);
  };
  // Logs grow all the time, so don't report them as files that changed.
  const std::string logs = processes_.log_dir();
  if (name == "read_file" && under(tool_path(ctx, name, input), logs)) {
    ToolResult res = run();
    hide_code(res.text);
    return res;
  }
  feedback_.before(name, input, cfg_.feedback, back_to_back, false, cancel_);
  ToolResult res = run();
  const std::string hits = name == "search" ? res.text : std::string();  // as it was, for the instructions
  ToolResult notes = empty_copy(res);
  feedback_.after(name, input, notes, cancel_, cfg_.feedback, true);
  // Lines the model already has: send only serane's word for that, not the lines as well.
  if (feedback_.repeated()) res.text.clear();
  hide_code(res.text);
  if (const size_t start = notes.text.find_first_not_of('\n'); start != std::string::npos)
    attach_note(res, tagged(kNoteTag, notes.text.substr(start)));
  // A command that failed still says which files it was about.
  if (cfg_.instructions && (!res.is_error || name == "bash"))
    if (std::string text = report(instructions_.for_tool(name, input, hits)); !text.empty()) append_note(res, text);
  return res;
}

ToolResult Agent::describe_tool(const std::string& tool) {
  const std::vector<Value> lists{lazy_tool_definitions(), tool_definitions(), Value(web_tool_definitions())};
  if (const Value* definition = find_definition(lists, tool)) return {definition->dump(), false, Value()};
  return failed("There is no on-demand tool " + tool + ".");
}

ToolResult Agent::run_external(const std::string& name, const Value& input, const ToolTraits& traits) {
  const bool automation = is_automation(name);
  feedback_.before(name, input, cfg_.feedback, false, traits.may_change, cancel_);
  ToolResult res = automation ? automation_.at(name)->call(name, input, *cancel_) : mcp_->call(name, input, *cancel_);
  if (automation && (cancel_->load() || res.text.starts_with("MCP error")))
    stop_automation();  // terminate outstanding actions and obtain fresh references next turn
  ToolResult notes = empty_copy(res);
  feedback_.after(name, input, notes, cancel_, cfg_.feedback, true);
  const auto hide_in = [this](Value& block) {
    if (Value* text = block.find("text"); text && text->is_string()) hide_code(text->str_mut());
  };
  hide_code(res.text);
  if (res.content.is_array())
    for (Value& b : res.content.items_mut()) hide_in(b);
  shorten(res);
  if (!notes.text.empty()) append_note(res, tagged(kNoteTag, notes.text));
  return res;
}

std::string Agent::process_news(bool flush_checks) {
  std::string news = processes_.news();
  if (cfg_.feedback && !news.empty()) {
    add_section(news, feedback_.poll(cancel_));
    if (flush_checks) add_section(news, feedback_.flush(cancel_));
  }
  const auto events = processes_.take_verification();
  if (cfg_.feedback) feedback_.verification(events);
  return news;
}

// What goes with tool results, or with the message that starts a turn or follows a compaction.
std::vector<std::string> Agent::deliver(Boundary at) {
  Notes out;
  if (at == Boundary::ToolResult || at == Boundary::LastToolResult) {
    out.add(tagged(kNoteTag, process_news()));
    if (cfg_.feedback && at == Boundary::LastToolResult) out.add(tagged(kNoteTag, feedback_.flush(cancel_)));
    save_feedback();
    out.add(mcp_news());
    return out.take();
  }
  std::string news = process_news(true);
  // Notes kept for the next turn go ahead of the news: the resume note first, then what was undone.
  if (at == Boundary::TurnStart) {
    if (!undone_.empty()) {
      std::string undone = undone_note();
      lead_with(news, undone);
      undone_.clear();
    }
    lead_with(news, resume_note_);
  }
  const std::string tools = mcp_news();
  if (cfg_.instructions) out.add(report(instructions_.start()));
  // A child agent only gets its task: whoever delegates can name a skill's file in it.
  const auto introduce_plugins = [&] {
    if (cfg_.plugins) out.add(tagged(kNoteTag, cfg_.plugins->skill_catalog()));
    const bool summarized = at == Boundary::Compaction || starts_with_summary();
    const char* reason = summarized ? "compact" : resumed_ ? "resume" : "start";
    out.add(tagged(kNoteTag, ask_hooks(HookEvent::SessionStart, {{"reason", reason}}).notes));
  };
  if (std::exchange(plugins_due_, false) && !cfg_.policy) introduce_plugins();
  out.add(tools);
  out.add(tagged(kNoteTag, news));
  return out.take();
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
  message.find("content")->items_mut().push_back(agent_detail::text_block(tagged(kNoteTag, summary)));
  change(messages_.size() - 1, 1, {std::move(message)});
  save_feedback();
}

}  // namespace ax
