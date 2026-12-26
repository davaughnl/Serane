// A turn: the loop that asks the model, approves and runs its tool calls, and hands back results.
#include "agent.hpp"
#include "agent_internal.hpp"
#include "mentions.hpp"
#include "read_batch.hpp"


#include <unistd.h>

#include <algorithm>
#include <cstring>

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

}  // namespace

// Haiku has no server-side refusal fallback.
bool Agent::fallbacks() const {
  return cfg_.fallbacks && cfg_.messages.fallbacks && cfg_.model.find("haiku") == std::string::npos;
}

ToolTraits Agent::classify(const std::string& name, const Value& input) const {
  if (is_automation(name)) return automation_traits(name, input, cfg_.approvals);
  ToolTraits traits;
  // exec itself changes nothing: each call its script makes is classified on its own.
  if (name == "mcp" || name == "tools" || name == "wake" || name == "exec" || gx_tool_only_reads(name, input)) return {false, false, false};
  if (name == "task") return {true, false, false};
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
  if (cfg_.approvals == ApprovalMode::Sudo) traits.approval = false;
  for (const auto& key : always_allow_)
    if (traits.approval && always_covers(key, name, input, cfg_.cwd)) traits.approval = false;
  return traits;
}

std::string Agent::refuse(const std::string& name, const json::Value& input) const {
  if (const auto it = broken_.find(name); it != broken_.end()) return it->second;
  if (name != "tools" && cfg_.policy)  // the loader is checked against its target tool below
    if (std::string no = cfg_.policy->refuse(name, input, cfg_.cwd); !no.empty()) return no;
  if (is_automation(name)) return check_automation(name, input);
  if (name == "tools") {
    if (std::string no = loader_problem(input); !no.empty()) return no;
    const std::string& tool = input["tool"].as_str();
    if (cfg_.policy && !cfg_.policy->tools.count(tool)) return "Not run: this role can't use " + tool + ".";
    if (is_web_tool(tool) && !cfg_.web) return kWebOff;
    return input["action"].as_str() == "call" ? "Not run: \"input\" must be an object with " + tool + "'s parameters." : "";
  }
  if (is_web_tool(name)) {
    if (!cfg_.web) return kWebOff;
    const std::string problem = web_problem(name, input);
    return problem.empty() ? "" : "Not run: " + problem + ".";
  }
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

ToolResult Agent::run_call(const std::string& id, const std::string& name, const Value& input, CallRun& run,
                          size_t index, const std::function<void()>& schedule_reads, std::string* nested_checks) {
  ToolResult res;
  bool back_to_back = run.after_bash && name == "bash";
  const bool saved = run.after_save && back_to_back;
  run.after_bash = run.after_save = false;
  // Every way out before the tool runs; an interrupt also stops the calls that follow.
  const auto skip = [&](std::string why) {
    if (cancel_->load()) run.stop = true;
    return refused(std::move(why));
  };
  if (std::string no = refuse(name, input); !no.empty()) return refused(std::move(no));  // don't ask to approve what can't work
  if (std::string problem = check_mcp(name, input); !problem.empty()) {
    hide_code(problem);
    return skip(std::move(problem));
  }
  bool allowed = true;
  std::string feedback;
  const auto traits = classify(name, input);
  std::string ask;
  if (hooked(HookEvent::PreTool, name)) {
    back_to_back = false;  // a hook can take a while too
    if (std::string no = check_call(name, input, ask); !no.empty()) return skip("Not run: " + no);
  }
  if (traits.approval || !ask.empty()) {
    back_to_back = false;  // the user can take any amount of time
    std::string about = name == "process" ? processes_.about(input) : "";
    if (!ask.empty()) about += (about.empty() ? "" : "\n") + ask;
    Frontend::Approval a = fe_->approve(id, name, input, about, feedback);
    if (a == Frontend::Approval::AllowAlways && ask.empty()) {  // a hook that asks does so each time
      std::string key = always_key(name, input, cfg_.cwd);
      if (!key.empty()) always_allow_.insert(key);
    }
    allowed = a != Frontend::Approval::Deny;
  }
  const bool may_change = allowed && traits.may_change;
  // Nothing has happened since the save after the last command, but that has to finish before anything does.
  if (may_change && saved && back_to_back) finish_saving();
  else if (may_change && !cancel_->load()) save_files("", cancel_);
  if (cancel_->load()) return skip("Not run: the user interrupted.");
  if (!allowed) {
    if (!feedback.empty()) return refused("The user denied this tool call and said: " + feedback);
    run.stop = true;  // a plain "no" hands control back
    return refused("The user denied this tool call.");
  }
  // On disk first if it may change something, so it's never taken for a call that didn't start. An exec
  // script's calls are covered by the exec call's own record.
  if (!nested_checks) save(Value(Object{{"type", "call"}, {"id", id}}), may_change || name == "exec");
  fe_->tool_running(id);
  command_calls_ = {};
  command_calls_.id = id;
  command_calls_.command = name == "bash" ? tool_summary(name, input) : "";
  ++tool_executions_;
  const auto tool_started = std::chrono::steady_clock::now();
  if (traits.parallel_read && !traits.approval && run.batch->empty() && schedule_reads) schedule_reads();
  if (name == "exec") {
    res = run_exec(id, input, run);
  } else {
    res = execute(name, input, back_to_back, traits, *run.batch, index, id);
    // An exec script's own writes aren't in writes_left: the script sees each check as it goes.
    if (!nested_checks && is_file_write_tool(name))
      for (const auto& path : tool_paths(ToolContext{cfg_.cwd}, name, input))
        if (auto it = run.writes_left.find(path); it != run.writes_left.end() && !--it->second) run.writes_left.erase(it);
    if (cfg_.feedback && is_file_write_tool(name) && (!res.is_error || !res.changes.empty())) {
      std::vector<std::string> paths;
      if (name == "apply_patch") {
        for (const auto& change : res.changes)
          if (!change.deleted) paths.push_back(change.path);
      } else paths.push_back(tool_path(ToolContext{cfg_.cwd}, name, input));
      // Later writes check it, or the end of the response does if they don't run.
      if (!nested_checks) std::erase_if(paths, [&](const std::string& path) { return run.writes_left.contains(path); });
      std::vector<std::string> passed;
      auto diagnostics = feedback_.check_edits(paths, cancel_, &passed);
      // Say so when a write checks out, or the model tends to spend a call confirming it by hand.
      if (passed.size() == 1 && paths.size() == 1) res.text += "\nSyntax check passed.";
      else if (!passed.empty()) {
        res.text += "\nSyntax checks passed:";
        for (const auto& path : passed) res.text += " " + visible(path);
      }
      if (!diagnostics.empty()) {
        if (nested_checks) *nested_checks = std::move(diagnostics);
        else append_note(res, tagged(kNoteTag, diagnostics));
      }
    }
    tool_ms_ += std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - tool_started).count();
  }
  if (std::string calls = report_calls(); !calls.empty()) append_note(res, calls);
  if (command_calls_.declined) run.stop = true;  // as for one the model makes itself
  const bool noted = hooked(HookEvent::PostTool, name);
  if (noted)  // before the files are saved, so what a hook changes, such as by formatting, is part of the call
    if (std::string notes = notes_on_call(name, input, res); !notes.empty()) {
      if (nested_checks) *nested_checks += (nested_checks->empty() ? "" : "\n") + notes;
      else append_note(res, tagged(kNoteTag, notes));
    }
  if (may_change) {
    save_files_soon(name + " " + tool_summary(name, input));  // even if it was interrupted
    std::vector<std::string> done = std::move(command_calls_.changes);
    done.push_back(name + " " + tool_summary(name, input).substr(0, 200) + (res.is_error ? " (failed)" : ""));
    for (const std::string& what : done) {
      ++*run.listed;
      if (*run.listed <= kMaxListed) *run.did += "\n- " + what;
      else if (*run.listed == kMaxListed + 1) *run.did += "\n- and more";
    }
  }
  run.after_bash = name == "bash" && !noted;
  run.after_save = may_change;
  if (cancel_->load()) run.stop = true;
  return res;
}

std::string Agent::run_turn(json::Array user_content) {
  auto not_started = [this](const char* reason) {
    TurnStats stats;
    stats.stop_reason = reason;
    fe_->turn_end(stats);
    return stats.stop_reason;
  };
  if (cfg_.api == Api::OpenAICompletions &&
      std::any_of(user_content.begin(), user_content.end(), [](const Value& b) { return b["type"].as_str() == "image"; })) {
    const auto* model = find_provider_model(cfg_.provider, cfg_.model);
    if (!model || !model->images) {
      fe_->notice(Frontend::Level::Error, "This model accepts text only. Choose a vision model to send an image.");
      return not_started("error");
    }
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
  if (wakes_) {
    wakes_->set_idle(false);
    if (!woken_) {
      wakes_->user_spoke();
      // Rules that fired while wakes were paused, or just as the user wrote: this turn gets them.
      if (std::string fired = wakes_->take_fired(); !fired.empty())
        add_note("These wake rules fired before the user's message:\n" + fired);
    }
    if (std::string notices = wakes_->take_notices(); !notices.empty()) add_note(notices);
  }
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
  size_t listed = 0;
  std::string did;  // what tools may have changed, in case this turn has to be undone
  feedback_.begin_batch();
  std::vector<std::string> notes = deliver(Boundary::TurnStart);
  if (!hook_notes.empty()) notes.push_back(tagged(kNoteTag, hook_notes));
  // These are only sent once, even if the prompt is undone: they may be why.
  Array attached;
  std::vector<Attachment> kept;  // except these, if the prompt is rejected
  Array content;                 // the notes, then the attachments, then what the user sent
  content.reserve(notes.size() + attachments_.size() + user_content.size());
  for (const std::string& note : notes) content.push_back(text_block(note));
  for (const Attachment& a : attachments_) {
    content.push_back(text_block(tagged(kNoteTag, a.text)));
    attached.push_back(a.label);
    if (a.keep) kept.push_back(a);
  }
  attachments_.clear();
  content.insert(content.end(), std::make_move_iterator(user_content.begin()), std::make_move_iterator(user_content.end()));
  const bool had_attachments = attached.size() > kept.size();
  Object more{{"kind", "prompt"}};
  if (!attached.empty()) more.emplace_back("attached", Value(std::move(attached)));
  Value prompt = user_message(std::move(content));
  check_settings();  // for the model's catalog entry and the history's effort
  mark_effort(prompt);
  change(messages_.size(), 0, {std::move(prompt)}, std::move(more));

  append_feedback_state();
  auto t0 = std::chrono::steady_clock::now();
  const Usage used_before = totals_;
  const int requests_before = requests_, unpriced_before = unpriced_requests_;
  const double cost_before = cost_;
  cache_warned_ = false;
  TurnStats stats;
  stats.stop_reason = "end_turn";
  StreamAccumulator acc{StreamCallbacks{}};
  bool answered = false;     // the model has replied to the prompt
  int holds = 0;             // times a plugin's hook had the model go on
  int follow_ups = 0;        // sent since a reply that got somewhere
  bool new_message = false;  // the last message is one from add_messages() that it hasn't replied to

  for (int requests = 0;; ++requests) {
    if (cfg_.max_turns > 0 && requests >= cfg_.max_turns) {
      fe_->notice(Frontend::Level::Warn, "Stopped after " + std::to_string(requests) +
                                             " model request" + (requests == 1 ? "" : "s") + " (--max-turns).");
      stats.stop_reason = "max_turns";
      break;
    }
    fold_old_results();
    compact_if_needed();
    append_feedback_state();
    if (cancel_->load()) {
      stats.stop_reason = "cancelled";
      break;
    }
    // Every tool call has its result by now.
    if (answered && messages_.back()["role"].as_str() == "user" && add_messages("")) new_message = true;
    Rejected rejected;
    if (!send(acc, false, rejected)) {
      if (interrupted_ && !cancel_->load()) {
        // If they took the messages back in the meantime, this just asks again.
        if (add_messages(interrupted_note(partial_))) new_message = true;
        continue;
      }
      stats.stop_reason = cancel_->load() ? "cancelled" : "error";
      if (!answered && !rejected.problem.empty()) {
        // Keeping the prompt could make every later request fail too.
        undo_turn(turn_.undone);
        const bool again = !kept.empty() && !rejected.too_long;  // too long now is too long next time
        fe_->notice(Frontend::Level::Warn, std::string("Your message was not added to the conversation.") +
                                               (had_attachments ? " Neither were the chats attached to it." : "") +
                                               (again ? " The handoff goes with your next one." : ""));
        if (again) attachments_.insert(attachments_.begin(), kept.begin(), kept.end());
      } else if (new_message && !rejected.problem.empty()) {
        change(messages_.size() - 1, 1, {}, {{"kind", "unsent"}});
        fe_->notice(Frontend::Level::Warn, "Your last message was not added to the conversation.");
      }
      break;
    }
    answered = true;
    new_message = false;
    known_mcp_.defined.insert(known_mcp_.unread.begin(), known_mcp_.unread.end());
    known_mcp_.unread.clear();
    context_tokens_ = acc.usage.input + acc.usage.cache_read + acc.usage.cache_write + acc.usage.output;

    if (acc.stop_reason == "refusal") {
      // A refusal can cut a tool call off mid-input, and what led to it would probably be refused
      // again, so drop the whole turn. What its tools did still happened, so tell the model next time.
      undo_turn(turn_.undone + did);
      fe_->notice(Frontend::Level::Warn, std::string("The model declined this request; it was removed from the conversation, with any messages you sent during it.") +
                                             (did.empty() ? "" : " Anything its tools changed is still there.") +
                                             (had_attachments ? " The chats attached to it were removed too." : ""));
      stats.stop_reason = "refusal";
      break;
    }

    // An empty message would make the next request fail.
    const bool has_reply = has_answer(acc.blocks);
    if (has_reply || (acc.stop_reason == "pause_turn" && !acc.blocks.empty()))
      push(reply_message(cfg_.api, acc, cfg_.model));
    if (acc.stop_reason == "pause_turn") continue;

    std::vector<size_t> tool_idx;
    for (size_t i = 0; i < acc.blocks.size(); ++i)
      if (acc.blocks[i]["type"].as_str() == "tool_use") tool_idx.push_back(i);
    if (tool_idx.empty()) {
      // Models sometimes stop after only thinking, or run into the output limit, with the task unfinished.
      // After a wake, saying nothing is a fine answer.
      const bool cut_off = acc.stop_reason == "max_tokens";
      const bool silent = !has_reply && acc.stop_reason == "end_turn" && !woken_;
      if ((cut_off || silent) && follow_ups < kMaxFollowUps) {
        ++follow_ups;
        follow_up(cut_off, follow_ups, kMaxFollowUps);
        continue;
      }
      if (silent) {
        fe_->notice(Frontend::Level::Warn, "The model sent no reply.");
        stats.stop_reason = "no_reply";
        break;
      }
      if (acc.stop_reason == "end_turn" && held_by_hooks(holds)) continue;
      stats.stop_reason = acc.stop_reason.empty() ? "error" : acc.stop_reason;
      break;
    }

    follow_ups = 0;
    Array results;
    feedback_.begin_batch();
    ReadBatch batch;
    CallRun run{&did, &listed, &batch};
    for (size_t i : tool_idx) {
      const Value& b = acc.blocks[i];
      if (is_file_write_tool(b["name"].as_str()) && !acc.input_errors.count(i))
        for (const auto& path : tool_paths(ToolContext{cfg_.cwd}, b["name"].as_str(), b["input"])) ++run.writes_left[path];
    }
    bool& stop = run.stop;
    for (size_t pos = 0; pos < tool_idx.size(); ++pos) {
      const size_t i = tool_idx[pos];
      ++tool_attempts_;
      const Value& b = acc.blocks[i];
      const std::string& id = b["id"].as_str();
      std::string mcp_name;
      Value mcp_input;
      const bool unwrapped = unwrap_mcp(b["name"].as_str(), b["input"], mcp_name, mcp_input) ||
                             unwrap_lazy(b["name"].as_str(), b["input"], mcp_name, mcp_input);
      const std::string& name = unwrapped ? mcp_name : b["name"].as_str();
      const Value& input = unwrapped ? mcp_input : b["input"];
      ToolResult res;
      fe_->tool_start(id, name, input);

      std::string not_run;
      if (stop) {
        not_run = "Not run: the user interrupted or declined an earlier tool call.";
      } else if (send_now()) {
        not_run = "Not run: the user sent a message first. Read it, then decide whether this is still needed.";
      } else if (truncated(acc.stop_reason)) {
        not_run = "Not run: the response was cut off (" + acc.stop_reason + "), so this input may be truncated. Retry with a "
                  "smaller input (for example, write the file in parts).";
      } else if (auto it = acc.input_errors.find(i); it != acc.input_errors.end()) {
        not_run = "Not run: the tool input was not valid JSON (" + it->second + "). Retry the call.";
      }
      if (!not_run.empty()) {
        res = refused(std::move(not_run));
        run.after_bash = run.after_save = false;
      } else {
        // Reads that follow a read run alongside it.
        auto runs_alongside = [&](size_t next) {
          const Value& call = acc.blocks[next];
          const auto& tool = call["name"].as_str();
          const auto& args = call["input"];
          const bool reads = tool == "read_file" || tool == "search" || is_web_tool(tool);
          return reads && !acc.input_errors.count(next) && refuse(tool, args).empty() && !classify(tool, args).approval &&
                 !hooked(HookEvent::PreTool, tool) && !cancel_->load() && !send_now() &&
                 batch.schedule(next, tool, args, ToolContext{cfg_.cwd, cancel_});
        };
        auto schedule = [&] {
          const size_t end = std::min(tool_idx.size(), pos + ReadBatch::width);
          for (size_t j = pos + 1; j < end && runs_alongside(tool_idx[j]); ++j) ++parallel_reads_;
        };
        res = run_call(id, name, input, run, i, schedule);
      }
      for (const std::string& note : deliver(i == tool_idx.back() ? Boundary::LastToolResult : Boundary::ToolResult))
        append_note(res, note);
      ToolResult shown = res;
      shown.text = untagged(std::move(shown.text));
      fe_->tool_end(id, name, input, shown);

      keep_images(res);
      results.push_back(result_block(id, res));
      if (log_) save(Value(Object{{"type", "result"}, {"process", processes_.last_id()}, {"block", results.back()}}));
    }
    save(Value(Object{{"type", "results"}}));  // the same as pushing this message
    messages_.push_back(user_message(std::move(results)));
    if (stop) {
      stats.stop_reason = cancel_->load() ? "cancelled" : "denied";
      break;
    }
  }

  stats.usage = {totals_.input - used_before.input, totals_.output - used_before.output,
                 totals_.cache_read - used_before.cache_read, totals_.cache_write - used_before.cache_write};
  stats.requests = requests_ - requests_before;
  stats.generation_rate_sum = generation_rate_sum_;
  stats.generation_requests = generation_requests_;
  stats.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  // With a ChatGPT plan nothing is paid for each request, so a price would mislead.
  if (cost_ > cost_before && unpriced_requests_ == unpriced_before && cfg_.provider != "chatgpt") stats.cost = cost_ - cost_before;
  fe_->turn_end(stats);
  finish_saving();
  if (!processes_.list().empty()) save_files("background processes", nullptr);
  if (!changed_.empty()) {
    fe_->files_changed(changed_.size());
    undo_.tidy();
  }
  for (const auto& p : processes_.list()) fe_->notice(Frontend::Level::Info, visible(p));
  start_warming();
  return stats.stop_reason;
}

}  // namespace ax
