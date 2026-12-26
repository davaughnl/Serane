// A turn: the loop that asks the model, approves and runs its tool calls, and hands back results.
#include "agent.hpp"
#include "agent_internal.hpp"
#include "mentions.hpp"
#include "read_batch.hpp"

#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <optional>

#include "mcp.hpp"
#include "plugins.hpp"
#include "provider.hpp"
#include "task_group.hpp"
#include "shell_policy.hpp"
#include "tags.hpp"

namespace ax {

using namespace agent_detail;

namespace {

using json::Array;
using json::Object;
using json::Value;

// How often in a row a reply that ends the turn without finishing it is followed up.
constexpr int kMaxFollowUps = 3;

constexpr size_t kMaxPartial = 8000;  // of an interrupted reply that is passed on

Value text_block(std::string text) { return Value(Object{{"type", "text"}, {"text", std::move(text)}}); }

Value user_message(Array content) { return Value(Object{{"role", "user"}, {"content", Value(std::move(content))}}); }

std::string joined(const std::vector<std::string>& items) {
  std::string out;
  for (const auto& item : items) out += (out.empty() ? "" : ", ") + item;
  return out;
}

// Whether a reply says or does anything. Thinking alone doesn't, and some APIs refuse it back on its own.
bool has_answer(const std::vector<Value>& blocks) {
  return std::any_of(blocks.begin(), blocks.end(), [](const Value& b) {
    const std::string& type = b["type"].as_str();
    if (type == "text") return b["text"].as_str().find_first_not_of(" \t\r\n") != std::string::npos;
    return type != "thinking" && type != "redacted_thinking";
  });
}

// The reply as it goes into the conversation.
Value reply_message(Api api, const StreamAccumulator& acc, const std::string& model) {
  Value reply(Object{{"role", "assistant"}, {"content", Value(Array(acc.blocks.begin(), acc.blocks.end()))}});
  if (api == Api::AnthropicMessages) return reply;
  if (api == Api::OpenAIResponses) reply.set("items", Value(acc.items));
  reply.set("model", model);
  return reply;
}

// What to tell the model about a reply the user cut short to send a message.
std::string interrupted_note(const std::string& partial) {
  if (partial.empty()) return "";
  size_t from = partial.size() > kMaxPartial ? partial.size() - kMaxPartial : 0;
  // Not in the middle of a UTF-8 character.
  while (from < partial.size() && (static_cast<unsigned char>(partial[from]) & 0xC0) == 0x80) ++from;
  return "The user interrupted your reply to send the message below. The reply isn't in the conversation, but they had "
         "seen this much of it" + std::string(from ? " (only the end is shown)" : "") + ":\n\n" + partial.substr(from);
}

// Whether the response stopped early, so a tool call's input may be incomplete.
bool truncated(const std::string& stop_reason) {
  return stop_reason == "max_tokens" || stop_reason == "model_context_window_exceeded" || stop_reason == "incomplete";
}

// Results marked as errors may only be able to hold text, so say it in words if there are images.
void keep_images(ToolResult& res) {
  if (!res.is_error || !res.content.is_array()) return;
  const auto& items = res.content.items();
  if (std::all_of(items.begin(), items.end(), [](const Value& c) { return c["type"].as_str() == "text"; })) return;
  Array& content = res.content.items_mut();
  content.insert(content.begin(), text_block("The tool reported an error:"));
  res.is_error = false;
}

Value result_block(const std::string& id, const ToolResult& res) {
  Object block{{"type", "tool_result"}, {"tool_use_id", id}};
  if (res.content.is_array() && res.content.size() > 0) block.emplace_back("content", res.content);
  else block.emplace_back("content", res.text.empty() ? std::string("(empty)") : res.text);
  if (res.is_error) block.emplace_back("is_error", true);
  return Value(std::move(block));
}

// Why the on-demand tool loader can't do what `input` asks, for reasons that don't depend on the session.
std::string loader_problem(const Value& input) {
  const std::string& action = input["action"].as_str();
  if (action != "call" && action != "describe") return "Not run: \"action\" must be call or describe.";
  const std::string& tool = input["tool"].as_str();
  return is_lazy_tool(tool) ? "" : "Not run: there is no on-demand tool " + tool + ".";
}

constexpr const char* kWebOff = "Not run: the web tools are turned off (--no-web or SERANE_WEB=off).";

// The result of a call that isn't run, with `why` for the model.
ToolResult refused(std::string why) { return {std::move(why), true, Value()}; }

// Tools that change nothing, here or elsewhere. exec changes nothing itself: each call its script makes is
// classified on its own.
bool only_reads(const std::string& name, const Value& input) {
  return name == "mcp" || name == "tools" || name == "wake" || name == "exec" || gx_tool_only_reads(name, input);
}

// Why this role or configuration can't use the loader for `input`, or "".
std::string loader_refusal(const Config& cfg, const Value& input) {
  if (std::string no = loader_problem(input); !no.empty()) return no;
  const std::string& tool = input["tool"].as_str();
  if (cfg.policy && !cfg.policy->tools.count(tool)) return "Not run: this role can't use " + tool + ".";
  if (is_web_tool(tool) && !cfg.web) return kWebOff;
  if (input["action"].as_str() != "call") return "";
  return "Not run: \"input\" must be an object with " + tool + "'s parameters.";
}

std::string web_refusal(const Config& cfg, const std::string& name, const Value& input) {
  if (!cfg.web) return kWebOff;
  const std::string problem = web_problem(name, input);
  return problem.empty() ? "" : "Not run: " + problem + ".";
}

void add_line(std::string& text, const std::string& line) { text += (text.empty() ? "" : "\n") + line; }

int64_t ms_since(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
}

}  // namespace

// Haiku has no server-side refusal fallback.
bool Agent::fallbacks() const {
  return cfg_.fallbacks && cfg_.messages.fallbacks && cfg_.model.find("haiku") == std::string::npos;
}

ToolTraits Agent::classify(const std::string& name, const Value& input) const {
  if (is_automation(name)) return automation_traits(name, input, cfg_.approvals);
  if (only_reads(name, input)) return {false, false, false};
  if (name == "task") return {true, false, false};

  ToolTraits traits;
  if (is_web_tool(name)) {
    // Nothing here changes, but the request leaves this computer. In auto mode, only an address that came from the
    // model alone asks: it could have been made to carry something to that site.
    const bool given = name == "web_search" || web_links_.knows_all(input);
    traits = {false, true, cfg_.approvals == ApprovalMode::Ask || !given};
  } else if (is_builtin_tool(name)) {
    traits.parallel_read = name == "read_file" || name == "search";
    if (traits.parallel_read) traits.may_change = false;
    if (name == "bash") traits.may_change = !is_read_only_command(input["command"].as_str());
    if (name == "process") traits.may_change = input["stop"].as_bool() || !input["input"].as_str().empty();
    traits.approval = tool_needs_approval(name, input, cfg_.cwd, processes_.log_dir(), auto_policy(cfg_.approvals));
    if (traits.approval && name == "read_file" && cfg_.plugins)
      traits.approval = !cfg_.plugins->in_skill(tool_path(ToolContext{cfg_.cwd}, name, input));
  } else if (mcp_) {
    const auto* tool = mcp_->find(name);
    // The outer wrapper can perform both reads and writes. Only the known reads above are exempt.
    traits.may_change = name == "mcp__gx-browser__gx_use_tool" || !tool || !tool->read_only;
    traits.approval = traits.may_change;
  }

  // What the user has already allowed.
  const bool allowed = cfg_.approvals == ApprovalMode::Sudo ||
                       std::any_of(always_allow_.begin(), always_allow_.end(), [&](const auto& key) {
                         return traits.approval && always_covers(key, name, input, cfg_.cwd);
                       });
  if (allowed) traits.approval = false;
  return traits;
}

std::string Agent::refuse(const std::string& name, const json::Value& input) const {
  if (const auto it = broken_.find(name); it != broken_.end()) return it->second;
  if (name != "tools" && cfg_.policy)  // the loader is checked against its target tool below
    if (std::string no = cfg_.policy->refuse(name, input, cfg_.cwd); !no.empty()) return no;
  if (is_automation(name)) return check_automation(name, input);
  if (name == "tools") return loader_refusal(cfg_, input);
  if (is_web_tool(name)) return web_refusal(cfg_, name, input);
  return name == "process" ? processes_.refuse(input) : feedback_.refuse_write(name, input);
}

std::string Agent::report(const Instructions::Loaded& loaded) {
  for (const auto& w : loaded.warnings) fe_->notice(Frontend::Level::Warn, w);
  const std::string paths = joined(loaded.paths);
  if (!paths.empty()) fe_->notice(Frontend::Level::Info, "instructions: " + paths);
  return tagged(kInstructionsTag, loaded.text);
}

void Agent::follow_up(bool cut_off, int n, int most) {
  fe_->notice(Frontend::Level::Info, std::string(cut_off ? "the reply hit the output limit" : "the model sent no reply") +
                                         "; asking it to go on (" + std::to_string(n) + "/" + std::to_string(most) + ")");
  const std::string note =
      cut_off ? "[serane] Your last reply was cut off by the output limit. Go on from where it stopped, in smaller steps."
              : "[serane] Your last reply had no text and no tool call. If the task isn't finished, go on with it. If it is, "
                "reply with a short summary.";
  go_on(note);
}

void Agent::go_on(const std::string& note) {
  Value message = user_message(Array{text_block(tagged(kNoteTag, note))});
  mark_effort(message);
  change(messages_.size(), 0, {std::move(message)}, {{"kind", "follow_up"}});
}

std::string Agent::run_turn(const std::string& text) {
  return run_turn(Array{text_block(text)});
}

std::string Agent::run_user_turn(const std::string& text) {
  trust_links(text);
  Array content{text_block(text)};
  const std::vector<Mention> mentions = find_mentions(text, cfg_.cwd);
  if (!mentions.empty()) {
    std::vector<std::string> names;
    for (const Mention& m : mentions) names.push_back(m.rel + (m.dir && m.rel.back() != '/' ? "/" : ""));
    fe_->notice(Frontend::Level::Info, "attached " + joined(names));
    content.push_back(text_block(tagged(kNoteTag, describe_mentions(mentions))));
  }
  return run_turn(std::move(content));
}

std::string Agent::run_woken_turn(const std::string& note) {
  woken_ = true;
  feedback_.events().publish({EventKind::Wake, "", note});
  const std::string text = "Woken by your wake rules, not by a message from the user:\n" + note;
  const std::string stop = run_turn(Array{text_block(tagged(kNoteTag, text))});
  woken_ = false;
  return stop;
}

// ---- one tool call ----

// Takes a call through its stages: whether it can run, whether it may, running it, and what is told afterwards.
struct Agent::Call {
  Agent& agent;
  const std::string& id;
  const std::string& name;
  const Value& input;
  CallRun& run;
  size_t index;
  const std::function<void()>& schedule_reads;
  std::string* nested_checks;  // set for an exec script's calls
  ToolTraits traits{};
  bool back_to_back = false;  // nothing has happened since a bash call before this one
  bool saved = false;         // and the files were saved after it
  std::string ask;            // why a hook wants the user asked
  std::string feedback;       // what the user said on declining
  bool allowed = true;
  bool may_change = false;

  ToolResult go() {
    back_to_back = run.after_bash && name == "bash";
    saved = run.after_save && back_to_back;
    run.after_bash = run.after_save = false;
    if (std::optional<ToolResult> no = blocked()) return std::move(*no);
    get_approval();
    save_before();
    if (agent.cancel_->load()) return skip("Not run: the user interrupted.");
    if (!allowed) return denied();
    record_start();
    ToolResult res = perform();
    finish(res);
    return res;
  }

  // Every way out before the tool runs; an interrupt also stops the calls that follow.
  ToolResult skip(std::string why) {
    if (agent.cancel_->load()) run.stop = true;
    return refused(std::move(why));
  }

  // Why the call can't run, if it can't. Comes first, so nobody is asked to approve what can't work.
  std::optional<ToolResult> blocked() {
    if (std::string no = agent.refuse(name, input); !no.empty()) return refused(std::move(no));
    if (std::string problem = agent.check_mcp(name, input); !problem.empty()) {
      agent.hide_code(problem);
      return skip(std::move(problem));
    }
    traits = agent.classify(name, input);
    if (!agent.hooked(HookEvent::PreTool, name)) return {};
    back_to_back = false;  // a hook can take a while too
    if (std::string no = agent.check_call(name, input, ask); !no.empty()) return skip("Not run: " + no);
    return {};
  }

  void get_approval() {
    if (!traits.approval && ask.empty()) return;
    back_to_back = false;  // the user can take any amount of time
    std::string about = name == "process" ? agent.processes_.about(input) : "";
    if (!ask.empty()) add_line(about, ask);
    const Frontend::Approval answer = agent.fe_->approve(id, name, input, about, feedback);
    if (answer == Frontend::Approval::AllowAlways && ask.empty()) {  // a hook that asks does so each time
      const std::string key = always_key(name, input, agent.cfg_.cwd);
      if (!key.empty()) agent.always_allow_.insert(key);
    }
    allowed = answer != Frontend::Approval::Deny;
  }

  void save_before() {
    may_change = allowed && traits.may_change;
    if (!may_change) return;
    // Nothing has happened since the save after the last command, but that has to finish before anything does.
    if (saved && back_to_back) agent.finish_saving();
    else if (!agent.cancel_->load()) agent.save_files("", agent.cancel_);
  }

  ToolResult denied() {
    if (!feedback.empty()) return refused("The user denied this tool call and said: " + feedback);
    run.stop = true;  // a plain "no" hands control back
    return refused("The user denied this tool call.");
  }

  void record_start() {
    // On disk first if it may change something, so it's never taken for a call that didn't start. An exec
    // script's calls are covered by the exec call's own record.
    if (!nested_checks) agent.save(Value(Object{{"type", "call"}, {"id", id}}), may_change || name == "exec");
    agent.fe_->tool_running(id);
    agent.command_calls_ = {};
    agent.command_calls_.id = id;
    agent.command_calls_.command = name == "bash" ? tool_summary(name, input) : "";
    ++agent.tool_executions_;
  }

  ToolResult perform() {
    const auto started = std::chrono::steady_clock::now();
    if (traits.parallel_read && !traits.approval && run.batch->empty() && schedule_reads) schedule_reads();
    if (name == "exec") return agent.run_exec(id, input, run);
    ToolResult res = agent.execute(name, input, back_to_back, traits, *run.batch, index, id);
    count_write();
    if (agent.cfg_.feedback && is_file_write_tool(name) && (!res.is_error || !res.changes.empty())) check_written(res);
    agent.tool_ms_ += ms_since(started);
    return res;
  }

  // An exec script's own writes aren't in writes_left: the script sees each check as it goes.
  void count_write() {
    if (nested_checks || !is_file_write_tool(name)) return;
    for (const auto& path : tool_paths(ToolContext{agent.cfg_.cwd}, name, input))
      if (auto it = run.writes_left.find(path); it != run.writes_left.end() && !--it->second) run.writes_left.erase(it);
  }

  std::vector<std::string> written_paths(const ToolResult& res) const {
    if (name != "apply_patch") return {tool_path(ToolContext{agent.cfg_.cwd}, name, input)};
    std::vector<std::string> paths;
    for (const auto& change : res.changes)
      if (!change.deleted) paths.push_back(change.path);
    return paths;
  }

  // Syntax-checks what was written, and says how that went.
  void check_written(ToolResult& res) {
    std::vector<std::string> paths = written_paths(res);
    // Later writes check it, or the end of the response does if they don't run.
    if (!nested_checks) std::erase_if(paths, [&](const std::string& path) { return run.writes_left.contains(path); });
    std::vector<std::string> passed;
    std::string diagnostics = agent.feedback_.check_edits(paths, agent.cancel_, &passed);
    // Say so when a write checks out, or the model tends to spend a call confirming it by hand.
    if (passed.size() == 1 && paths.size() == 1) {
      res.text += "\nSyntax check passed.";
    } else if (!passed.empty()) {
      res.text += "\nSyntax checks passed:";
      for (const auto& path : passed) res.text += " " + visible(path);
    }
    if (diagnostics.empty()) return;
    if (nested_checks) *nested_checks = std::move(diagnostics);
    else append_note(res, agent.tagged(kNoteTag, diagnostics));
  }

  void finish(ToolResult& res) {
    if (std::string calls = agent.report_calls(); !calls.empty()) append_note(res, calls);
    if (agent.command_calls_.declined) run.stop = true;  // as for one the model makes itself
    const bool noted = agent.hooked(HookEvent::PostTool, name);
    if (noted) add_hook_notes(res);  // before the files are saved, so what a hook changes is part of the call
    if (may_change) {
      agent.save_files_soon(name + " " + tool_summary(name, input));  // even if it was interrupted
      list_changes(res.is_error);
    }
    run.after_bash = name == "bash" && !noted;
    run.after_save = may_change;
    if (agent.cancel_->load()) run.stop = true;
  }

  // What plugins say about the call, such as after formatting what it wrote.
  void add_hook_notes(ToolResult& res) {
    const std::string notes = agent.notes_on_call(name, input, res);
    if (notes.empty()) return;
    if (nested_checks) add_line(*nested_checks, notes);
    else append_note(res, agent.tagged(kNoteTag, notes));
  }

  // Adds to what may have changed this turn.
  void list_changes(bool failed) {
    std::vector<std::string> done = std::move(agent.command_calls_.changes);
    done.push_back(name + " " + tool_summary(name, input).substr(0, 200) + (failed ? " (failed)" : ""));
    for (const std::string& what : done) {
      const size_t n = ++*run.listed;
      if (n <= kMaxListed) *run.did += "\n- " + what;
      else if (n == kMaxListed + 1) *run.did += "\n- and more";
    }
  }
};

ToolResult Agent::run_call(const std::string& id, const std::string& name, const Value& input, CallRun& run,
                          size_t index, const std::function<void()>& schedule_reads, std::string* nested_checks) {
  return Call{*this, id, name, input, run, index, schedule_reads, nested_checks}.go();
}

// ---- a turn ----

// What a turn keeps track of between its requests.
struct Agent::Loop {
  enum class Next { Request, Stop };

  Agent& agent;
  TurnStats stats{};
  StreamAccumulator acc{StreamCallbacks{}};
  std::vector<Attachment> kept{};  // attachments to send again if the prompt is rejected
  bool had_attachments = false;    // the prompt had some that aren't kept
  std::string did{};               // what tools may have changed, in case this turn has to be undone
  size_t listed = 0;
  bool answered = false;     // the model has replied to the prompt
  int holds = 0;             // times a plugin's hook had the model go on
  int follow_ups = 0;        // sent since a reply that got somewhere
  bool new_message = false;  // the last message is one from add_messages() that it hasn't replied to

  // The notes, then the attachments, then what the user sent.
  void add_prompt(Array user_content, const std::string& hook_notes) {
    agent.feedback_.begin_batch();
    std::vector<std::string> notes = agent.deliver(Boundary::TurnStart);
    if (!hook_notes.empty()) notes.push_back(agent.tagged(kNoteTag, hook_notes));
    // Notes are only sent once, even if the prompt is undone: they may be why.
    Array content;
    content.reserve(notes.size() + agent.attachments_.size() + user_content.size());
    for (const std::string& note : notes) content.push_back(text_block(note));
    Array labels;
    for (const Attachment& a : agent.attachments_) {
      content.push_back(text_block(agent.tagged(kNoteTag, a.text)));
      labels.push_back(a.label);
      if (a.keep) kept.push_back(a);
    }
    agent.attachments_.clear();
    content.insert(content.end(), std::make_move_iterator(user_content.begin()), std::make_move_iterator(user_content.end()));
    had_attachments = labels.size() > kept.size();
    Object record{{"kind", "prompt"}};
    if (!labels.empty()) record.emplace_back("attached", Value(std::move(labels)));
    Value prompt = user_message(std::move(content));
    agent.check_settings();  // for the model's catalog entry and the history's effort
    agent.mark_effort(prompt);
    agent.change(agent.messages_.size(), 0, {std::move(prompt)}, std::move(record));
  }

  // Requests and tool calls until the model is done, or something stops it.
  void go() {
    for (int requests = 0; step(requests) == Next::Request; ++requests) {}
  }

  Next stop(std::string reason) {
    stats.stop_reason = std::move(reason);
    return Next::Stop;
  }

  // One request and what follows from its reply.
  Next step(int requests) {
    const int most = agent.cfg_.max_turns;
    if (most > 0 && requests >= most) {
      agent.fe_->notice(Frontend::Level::Warn, "Stopped after " + std::to_string(requests) + " model request" +
                                                   (requests == 1 ? "" : "s") + " (--max-turns).");
      return stop("max_turns");
    }
    agent.fold_old_results();
    agent.compact_if_needed();
    agent.append_feedback_state();
    if (agent.cancel_->load()) return stop("cancelled");
    // Every tool call has its result by now.
    if (answered && agent.messages_.back()["role"].as_str() == "user" && agent.add_messages("")) new_message = true;
    Rejected rejected;
    if (!agent.send(acc, false, rejected)) return send_failed(rejected);
    note_reply();
    if (acc.stop_reason == "refusal") return declined();

    // An empty message would make the next request fail.
    const bool has_reply = has_answer(acc.blocks);
    const bool paused = acc.stop_reason == "pause_turn";
    if (has_reply || (paused && !acc.blocks.empty())) agent.push(reply_message(agent.cfg_.api, acc, agent.cfg_.model));
    if (paused) return Next::Request;

    std::vector<size_t> calls;
    for (size_t i = 0; i < acc.blocks.size(); ++i)
      if (acc.blocks[i]["type"].as_str() == "tool_use") calls.push_back(i);
    if (calls.empty()) return no_calls(has_reply);
    follow_ups = 0;
    return run_tools(calls);
  }

  Next send_failed(const Rejected& rejected) {
    if (agent.interrupted_ && !agent.cancel_->load()) {
      // If they took the messages back in the meantime, this just asks again.
      if (agent.add_messages(interrupted_note(agent.partial_))) new_message = true;
      return Next::Request;
    }
    const bool cancelled = agent.cancel_->load();
    if (!rejected.problem.empty()) {
      if (!answered) drop_prompt(rejected.too_long);
      else if (new_message) drop_new_message();
    }
    return stop(cancelled ? "cancelled" : "error");
  }

  // Keeping a rejected prompt could make every later request fail too.
  void drop_prompt(bool too_long) {
    agent.undo_turn(agent.turn_.undone);
    const bool again = !kept.empty() && !too_long;  // too long now is too long next time
    agent.fe_->notice(Frontend::Level::Warn, std::string("Your message was not added to the conversation.") +
                                                 (had_attachments ? " Neither were the chats attached to it." : "") +
                                                 (again ? " The handoff goes with your next one." : ""));
    if (again) agent.attachments_.insert(agent.attachments_.begin(), kept.begin(), kept.end());
  }

  void drop_new_message() {
    agent.change(agent.messages_.size() - 1, 1, {}, {{"kind", "unsent"}});
    agent.fe_->notice(Frontend::Level::Warn, "Your last message was not added to the conversation.");
  }

  void note_reply() {
    answered = true;
    new_message = false;
    auto& mcp = agent.known_mcp_;
    mcp.defined.insert(mcp.unread.begin(), mcp.unread.end());
    mcp.unread.clear();
    const Usage& u = acc.usage;
    agent.context_tokens_ = u.input + u.cache_read + u.cache_write + u.output;
  }

  // A refusal can cut a tool call off mid-input, and what led to it would probably be refused again, so drop
  // the whole turn. What its tools did still happened, so tell the model next time.
  Next declined() {
    agent.undo_turn(agent.turn_.undone + did);
    agent.fe_->notice(Frontend::Level::Warn,
                      std::string("The model declined this request; it was removed from the conversation, with any messages you sent during it.") +
                          (did.empty() ? "" : " Anything its tools changed is still there.") +
                          (had_attachments ? " The chats attached to it were removed too." : ""));
    return stop("refusal");
  }

  // A reply that calls nothing ends the turn, unless it stopped short.
  Next no_calls(bool has_reply) {
    // Models sometimes stop after only thinking, or run into the output limit, with the task unfinished.
    // After a wake, saying nothing is a fine answer.
    const bool cut_off = acc.stop_reason == "max_tokens";
    const bool finished = acc.stop_reason == "end_turn";
    const bool silent = !has_reply && finished && !agent.woken_;
    if ((cut_off || silent) && follow_ups < kMaxFollowUps) {
      agent.follow_up(cut_off, ++follow_ups, kMaxFollowUps);
      return Next::Request;
    }
    if (silent) {
      agent.fe_->notice(Frontend::Level::Warn, "The model sent no reply.");
      return stop("no_reply");
    }
    if (finished && agent.held_by_hooks(holds)) return Next::Request;
    return stop(acc.stop_reason.empty() ? "error" : acc.stop_reason);
  }

  Next run_tools(const std::vector<size_t>& calls) {
    Array results;
    agent.feedback_.begin_batch();
    ReadBatch batch;
    CallRun run{&did, &listed, &batch};
    count_writes(calls, run);
    for (size_t pos = 0; pos < calls.size(); ++pos) results.push_back(run_one(calls, pos, run));
    agent.save(Value(Object{{"type", "results"}}));  // the same as pushing this message
    agent.messages_.push_back(user_message(std::move(results)));
    if (run.stop) return stop(agent.cancel_->load() ? "cancelled" : "denied");
    return Next::Request;
  }

  void count_writes(const std::vector<size_t>& calls, CallRun& run) const {
    for (size_t i : calls) {
      const Value& b = acc.blocks[i];
      const std::string& tool = b["name"].as_str();
      if (!is_file_write_tool(tool) || acc.input_errors.count(i)) continue;
      for (const auto& path : tool_paths(ToolContext{agent.cfg_.cwd}, tool, b["input"])) ++run.writes_left[path];
    }
  }

  // Why the call at block `i` isn't run at all, or "".
  std::string why_not_run(size_t i, bool stopped) const {
    if (stopped) return "Not run: the user interrupted or declined an earlier tool call.";
    if (agent.send_now()) return "Not run: the user sent a message first. Read it, then decide whether this is still needed.";
    if (truncated(acc.stop_reason))
      return "Not run: the response was cut off (" + acc.stop_reason +
             "), so this input may be truncated. Retry with a smaller input (for example, write the file in parts).";
    if (const auto it = acc.input_errors.find(i); it != acc.input_errors.end())
      return "Not run: the tool input was not valid JSON (" + it->second + "). Retry the call.";
    return "";
  }

  // Reads that follow the read at `pos` run alongside it.
  void schedule_reads(const std::vector<size_t>& calls, size_t pos, ReadBatch& batch) {
    const size_t end = std::min(calls.size(), pos + ReadBatch::width);
    for (size_t j = pos + 1; j < end && run_alongside(calls[j], batch); ++j) ++agent.parallel_reads_;
  }

  // Starts block `next` on a worker, if it is a read that nothing has to happen before.
  bool run_alongside(size_t next, ReadBatch& batch) {
    const Value& call = acc.blocks[next];
    const std::string& tool = call["name"].as_str();
    const Value& args = call["input"];
    if (tool != "read_file" && tool != "search" && !is_web_tool(tool)) return false;
    if (acc.input_errors.count(next) || !agent.refuse(tool, args).empty() || agent.classify(tool, args).approval) return false;
    if (agent.hooked(HookEvent::PreTool, tool) || agent.cancel_->load() || agent.send_now()) return false;
    return batch.schedule(next, tool, args, ToolContext{agent.cfg_.cwd, agent.cancel_});
  }

  // Runs, or refuses, the call at `calls[pos]`, and returns its result block.
  Value run_one(const std::vector<size_t>& calls, size_t pos, CallRun& run) {
    const size_t i = calls[pos];
    ++agent.tool_attempts_;
    const Value& b = acc.blocks[i];
    const std::string& id = b["id"].as_str();
    std::string mcp_name;
    Value mcp_input;
    const bool unwrapped = unwrap_mcp(b["name"].as_str(), b["input"], mcp_name, mcp_input) ||
                           unwrap_lazy(b["name"].as_str(), b["input"], mcp_name, mcp_input);
    const std::string& name = unwrapped ? mcp_name : b["name"].as_str();
    const Value& input = unwrapped ? mcp_input : b["input"];
    agent.fe_->tool_start(id, name, input);

    ToolResult res;
    if (std::string no = why_not_run(i, run.stop); !no.empty()) {
      res = refused(std::move(no));
      run.after_bash = run.after_save = false;
    } else {
      res = agent.run_call(id, name, input, run, i, [&] { schedule_reads(calls, pos, *run.batch); });
    }
    const Boundary at = pos + 1 == calls.size() ? Boundary::LastToolResult : Boundary::ToolResult;
    for (const std::string& note : agent.deliver(at)) append_note(res, note);
    ToolResult shown = res;
    shown.text = agent.untagged(std::move(shown.text));
    agent.fe_->tool_end(id, name, input, shown);

    keep_images(res);
    Value block = result_block(id, res);
    if (agent.log_)
      agent.save(Value(Object{{"type", "result"}, {"process", agent.processes_.last_id()}, {"block", block}}));
    return block;
  }
};

bool Agent::accepts_content(const Array& content) const {
  if (cfg_.api != Api::OpenAICompletions) return true;
  const bool images = std::any_of(content.begin(), content.end(), [](const Value& b) { return b["type"].as_str() == "image"; });
  if (!images) return true;
  const auto* model = find_provider_model(cfg_.provider, cfg_.model);
  return model && model->images;
}

// What woke, or would have woken, the agent since it was last listening.
void Agent::hear_wakes() {
  if (!wakes_) return;
  wakes_->set_idle(false);
  if (!woken_) {
    wakes_->user_spoke();
    // Rules that fired while wakes were paused, or just as the user wrote: this turn gets them.
    if (std::string fired = wakes_->take_fired(); !fired.empty())
      add_note("These wake rules fired before the user's message:\n" + fired);
  }
  if (std::string notices = wakes_->take_notices(); !notices.empty()) add_note(notices);
}

// The saves and notices that close a turn.
void Agent::end_turn(TurnStats& stats) {
  fe_->turn_end(stats);
  finish_saving();
  if (!processes_.list().empty()) save_files("background processes", nullptr);
  if (!changed_.empty()) {
    fe_->files_changed(changed_.size());
    undo_.tidy();
  }
  for (const auto& p : processes_.list()) fe_->notice(Frontend::Level::Info, visible(p));
  start_warming();
}

std::string Agent::run_turn(json::Array user_content) {
  const auto not_started = [this](const char* reason) {
    TurnStats stats;
    stats.stop_reason = reason;
    fe_->turn_end(stats);
    return stats.stop_reason;
  };
  if (!accepts_content(user_content)) {
    fe_->notice(Frontend::Level::Error, "This model accepts text only. Choose a vision model to send an image.");
    return not_started("error");
  }
  // While a turn runs, events are its own doing or are reported in it; afterwards serane is idle again.
  struct IdleAgain {
    WakeHub* hub;
    Processes* processes;
    Feedback* feedback;
    ~IdleAgain() {
      if (!hub) return;
      // The turn's own file changes must arrive while it still counts as busy, or they would wake it.
      if (hub->has_file_rules()) feedback->sync_watcher();
      hub->set_idle(true, [this](int id) { return processes->told_exit(id); });
    }
  } idle_again{wakes_.get(), &processes_, &feedback_};
  hear_wakes();
  // First, so the conversation can be saved before any of it is sent.
  cancel_->store(false);
  if (!prepare_tools()) {
    fe_->notice(Frontend::Level::Warn, "Your message was not added to the conversation.");
    return not_started(cancel_->load() ? "cancelled" : "error");
  }
  std::string hook_notes;
  if (!accept_prompt(user_content, hook_notes)) return not_started(cancel_->load() ? "cancelled" : "blocked");
  std::string title;
  for (const Value& b : user_content)
    if (title.empty()) title = b["text"].as_str().substr(0, 400);
  if (messages_.empty()) start_saving(title);

  turn_ = {messages_.size(), false, {}, context_tokens_, instructions_, undone_, resume_note_, plugins_due_, known_mcp_};
  turn_id_ = Undo::new_turn();
  turn_title_ = title;
  changed_.clear();
  save_files("", cancel_);  // what the user has changed since

  Loop loop{*this};
  loop.add_prompt(std::move(user_content), hook_notes);
  append_feedback_state();
  const auto started = std::chrono::steady_clock::now();
  const Usage used_before = totals_;
  const int requests_before = requests_, unpriced_before = unpriced_requests_;
  const double cost_before = cost_;
  cache_warned_ = false;
  TurnStats& stats = loop.stats;
  stats.stop_reason = "end_turn";
  loop.go();

  stats.usage = {totals_.input - used_before.input, totals_.output - used_before.output,
                 totals_.cache_read - used_before.cache_read, totals_.cache_write - used_before.cache_write};
  stats.requests = requests_ - requests_before;
  stats.generation_rate_sum = generation_rate_sum_;
  stats.generation_requests = generation_requests_;
  stats.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
  // With a ChatGPT plan nothing is paid for each request, so a price would mislead.
  if (cost_ > cost_before && unpriced_requests_ == unpriced_before && cfg_.provider != "chatgpt") stats.cost = cost_ - cost_before;
  end_turn(stats);
  return stats.stop_reason;
}

}  // namespace ax
