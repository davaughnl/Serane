// What the model can do with MCP tools, and how their results are kept short.
#include <algorithm>
#include <chrono>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "agent.hpp"
#include "agent_internal.hpp"
#include "calls.hpp"
#include "mcp.hpp"
#include "mcp_catalog.hpp"
#include "tags.hpp"
#include "task_group.hpp"

namespace ax {

using namespace agent_detail;

namespace {

using json::Array;
using json::Object;
using json::Value;

constexpr int kMcpWaitMs = 1000;       // how long a first request waits for servers
constexpr int kMcpSearchMs = 15000;    // and a search of all of them
constexpr size_t kMaxDefinitions = 16000;  // bytes of them with a command's result
constexpr size_t kMaxResult = 12000;   // bytes of text from an MCP tool; the rest goes in a file
constexpr size_t kMaxTextBlocks = 100; // in a result; each one adds some JSON too
constexpr size_t kJsonPreviewBytes = 2800;
constexpr size_t kMaxPreviewJson = 1 << 20;

// Whether a row is worth showing for what it says about a failure.
bool failed_row(const Value& row) {
  const auto populated = [](const Value& v) { return v.as_bool() || !v.as_str().empty() || v.size() || v.as_num(); };
  if (populated(row["error"]) || populated(row["errors"]) || (row["ok"].is_bool() && !row["ok"].as_bool())) return true;
  const std::string& status = row["status"].as_str();
  return status == "error" || status == "failed" || status == "failure";
}

bool same_columns(const Value& a, const Value& b) {
  return std::equal(a.members().begin(), a.members().end(), b.members().begin(), b.members().end(),
                    [](const json::Member& x, const json::Member& y) { return x.first == y.first; });
}

// The first and last rows and the failed ones, or none if the rows differ in shape or too many failed.
std::vector<size_t> preview_rows(const Value& data) {
  if (data.at(0).members().empty()) return {};
  std::vector<size_t> shown{0};
  for (size_t i = 0; i < data.size(); ++i) {
    if (!same_columns(data.at(0), data.at(i))) return {};
    if (i > 0 && (i + 1 == data.size() || failed_row(data.at(i)))) shown.push_back(i);
    if (shown.size() > 5) return {};
  }
  return shown;
}

// The text of each object or array directly inside the array that starts at text[open], in turn, until
// `visit` returns false. Working on the original text keeps numbers as they were written.
template <class Visit>
void each_nested(std::string_view text, size_t open, Visit visit) {
  size_t start = 0;
  int depth = 0;
  bool quoted = false;
  for (size_t i = open + 1; i < text.size(); ++i) {
    const char c = text[i];
    if (quoted && c == '\\') {
      ++i;
    } else if (c == '"') {
      quoted = !quoted;
    } else if (!quoted && (c == '{' || c == '[')) {
      if (depth++ == 0) start = i;
    } else if (!quoted && (c == '}' || c == ']') && --depth == 0) {
      if (!visit(text.substr(start, i - start + 1))) return;
    }
  }
}

// Copies the chosen rows from the original text: writing parsed JSON out again can round large numeric IDs.
std::string json_row_preview(std::string_view text) {
  if (text.size() <= kMaxResult || text.size() > kMaxPreviewJson) return "";
  const size_t open = text.find_first_not_of(" \t\r\n");
  if (open == text.npos || text[open] != '[') return "";
  Value data;
  if (!json::try_parse(text, data) || data.size() < 8) return "";
  const std::vector<size_t> shown = preview_rows(data);
  if (shown.empty()) return "";

  std::string out = "[JSON preview: " + std::to_string(data.size()) + " rows, showing " + std::to_string(shown.size()) +
                    ". Row numbers are zero-based.]";
  size_t row = 0, selected = 0;
  each_nested(text, open, [&](std::string_view source) {
    if (row++ != shown[selected]) return true;
    if (out.size() + source.size() + 32 > kJsonPreviewBytes) return false;
    out += "\nRow " + std::to_string(row - 1) + ": ";
    out.append(source);
    return ++selected < shown.size();
  });
  return selected == shown.size() ? out : "";
}

// The server's id in mcp__<server>__<tool>.
std::string server_of(const std::string& tool) { return tool.substr(5, tool.find("__", 5) - 5); }

bool is_mcp_name(const std::string& name) { return name.starts_with("mcp__"); }

std::vector<McpServerView> views(const McpManager* mcp) { return mcp ? mcp->view() : std::vector<McpServerView>(); }

const McpTool* find_tool(const McpManager* mcp, const std::string& name) { return mcp ? mcp->find(name) : nullptr; }

// Adds to a list written with `between` between its items.
void add_item(std::string& list, const std::string& item, const char* between = ", ") {
  if (!list.empty()) list += between;
  list += item;
}

std::chrono::steady_clock::time_point after(int ms) {
  return std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
}

// ---- the tools of a conversation ----

std::string connecting_names(const McpManager& mcp) {
  std::string names;
  for (const McpServerView& s : mcp.view())
    if (s.state == McpServerView::Connecting) add_item(names, s.name);
  return names;
}

template <class Keep>
void keep_only(Array& definitions, Keep keep) {
  std::erase_if(definitions, [&](const Value& tool) { return !keep(tool["name"].as_str()); });
}

// The tools of a new conversation that are loaded only when the model asks for them.
std::vector<std::string> lazy_tools(const Config& cfg, bool exec_primary) {
  std::vector<std::string> lazy;
  // The first three are in every request unless they run as exec's host calls.
  if (exec_primary) lazy = {"search", "read_file", "bash"};
  lazy.insert(lazy.end(), {"write_file", "edit_file", "process", "web_search", "web_fetch"});
  std::erase_if(lazy, [&](const std::string& name) {
    return (is_web_tool(name) && !cfg.web) || (cfg.policy && !cfg.policy->tools.count(name));
  });
  return lazy;
}

// What is wrong with a call of the `mcp` tool itself, or "".
std::string mcp_request_problem(const Value& input) {
  const std::string& action = input["action"].as_str();
  if (action == "search") return "";
  if (action == "describe") return input["tool"].as_str().empty() ? "\"tool\" must be the tool's full name" : "";
  if (action != "call") return "\"action\" must be search, describe or call";
  return "Not run: \"tool\" must be an MCP tool's full name, mcp__<server>__<tool>, and \"input\" must be an object";
}

// ---- calls made by a command ----

// What the command gets back from a call that ran.
struct Answer {
  bool failed = false;
  std::string out, err;
};

Answer answer_for(const ToolResult& res, const Value& result, bool raw) {
  Answer a;
  a.failed = res.is_error || !result.is_object();
  if (!result.is_object()) {
    a.err = res.text;
  } else if (raw) {
    a.out = result.dump();
  } else {
    a.out = mcp_data(result, a.err);
    if (!a.failed) return a;
    if (!a.out.empty()) a.err = a.out + (a.err.empty() ? "" : "\n") + a.err;
    a.out.clear();
    if (a.err.empty()) a.err = "The tool failed.";
  }
  return a;
}

// "name (2 calls, 1 failed), ..." for the first kMaxListed tools a command called.
template <class Ran>
std::string list_calls(const Ran& ran) {
  std::string out;
  size_t listed = 0;
  for (const auto& [name, times] : ran) {
    if (++listed > kMaxListed) break;
    const auto [calls, failed] = times;
    add_item(out, name + " (" + std::to_string(calls) + (calls == 1 ? " call" : " calls") +
                      (failed ? ", " + std::to_string(failed) + " failed" : "") + ")");
  }
  if (ran.size() > kMaxListed) out += ", and " + std::to_string(ran.size() - kMaxListed) + " more";
  return out;
}

// What a command did with MCP tools, for the model.
template <class Calls>
std::string summarize(const Calls& calls) {
  std::string text = list_calls(calls.ran);
  if (!text.empty()) text = "MCP tools this command called: " + text;
  if (!calls.not_run.empty()) {
    add_item(text, "MCP calls by this command that weren't run:", "\n");
    for (const std::string& why : calls.not_run) text += "\n- " + why;
  }
  if (!calls.notes.empty()) add_item(text, calls.notes, "\n");
  return text;
}

// ---- long results ----

// Keeps the start and the end of `text`. `path` is where all of it is, or "".
std::string without_middle(const std::string& text, const std::string& path) {
  size_t tail = text.size() - kMaxResult / 2;
  while (tail < text.size() && (static_cast<unsigned char>(text[tail]) & 0xC0) == 0x80) ++tail;
  const std::string head = clip_text(text, kMaxResult / 2);
  return head + "\n[... " + std::to_string(tail - head.size()) + " bytes left out" +
         (path.empty() ? "; they couldn't be saved" : ". All of it is in " + path + ": search it, or read part of it") + " ...]\n" +
         text.substr(tail);
}

bool is_text_block(const Value& block) {
  const Value* text = block.find("text");
  return text && text->is_string();
}

// The text of all the blocks, and how many have some.
std::pair<std::string, size_t> joined_text(const Value& content) {
  std::string all;
  size_t texts = 0;
  for (const Value& b : content.items())
    if (is_text_block(b)) all += (texts++ ? "\n" : "") + b["text"].as_str();
  return {std::move(all), texts};
}

// One text block holding `text`, followed by the blocks that aren't text, such as images.
Value with_single_text(const Value& content, std::string text) {
  Array blocks = {Value(Object{{"type", "text"}, {"text", std::move(text)}})};
  for (const Value& b : content.items())
    if (!is_text_block(b)) blocks.push_back(b);
  return Value(std::move(blocks));
}

}  // namespace

bool Agent::prepare_tools() {
  if (tools_ready_) return true;
  // Conversations from before there was an `mcp` tool go on using the tools they were saved with.
  mcp_on_demand_ = !resumed_ && mcp_ && !mcp_->empty();
  if (resumed_)
    for (const Value& t : tools_.items()) mcp_on_demand_ = mcp_on_demand_ || t["name"].as_str() == "mcp";

  Array mcp_tools;
  if (mcp_ && mcp_on_demand_) {
    // Give the servers a moment, so the first request can say what they offer.
    const auto end = after(kMcpWaitMs);
    if (!mcp_->wait([&] { return cancel_->load() || std::chrono::steady_clock::now() >= end; })) {
      if (cancel_->load()) return false;
      if (const std::string names = connecting_names(*mcp_); !names.empty())
        fe_->notice(Frontend::Level::Info, "still connecting to MCP servers: " + visible(names));
    }
  } else if (mcp_) {
    if (!mcp_->wait_ready(cancel_)) return false;
    for (const auto& f : mcp_->failures()) fe_->notice(Frontend::Level::Warn, "MCP server " + visible(f));
    mcp_tools = mcp_->tool_definitions();
  }

  if (resumed_) {
    if (!mcp_on_demand_) check_saved_tools(mcp_tools);
    if (!prepare_automation(tools_.items_mut())) return false;
    tools_ready_ = true;
    return true;
  }

  Array defs = tool_definitions().items();
  // A child agent gets only what its role allows.
  if (cfg_.policy) keep_only(defs, [&](const std::string& name) { return cfg_.policy->tools.count(name) > 0; });
  // Exec-primary (--tools exec): search/read_file/bash run as exec host calls, not native tools,
  // so only apply_patch stays eager beside exec and the loader. Needs exec; without it, core mode.
  const bool exec_primary = cfg_.exec_tools && offers_exec(cfg_);
  if (exec_primary) keep_only(defs, [](const std::string& name) { return name == "apply_patch"; });
  if (!prepare_automation(defs)) return false;
  if (offers_exec(cfg_)) defs.push_back(exec_tool_definition(cfg_));
  // On-demand tools ride the `tools` loader instead of every request (see tools.hpp).
  if (const std::vector<std::string> lazy = lazy_tools(cfg_, exec_primary); !lazy.empty())
    defs.push_back(loader_tool_definition(lazy, exec_primary));
  if (mcp_on_demand_) defs.push_back(mcp_tool_definition());
  if (wakes_) defs.push_back(WakeHub::tool_definition());
  if (cfg_.team && !cfg_.policy) defs.push_back(task_tool_definition(*cfg_.team));
  tools_ = Value(std::move(defs));
  tools_ready_ = true;
  return true;
}

std::string Agent::mcp_news() {
  if (!mcp_on_demand_) return "";
  const size_t finished = mcp_ ? mcp_->finished() : 0;
  if (finished == known_mcp_.told) return "";
  known_mcp_.told = finished;
  if (mcp_)
    for (const auto& f : mcp_->failures())
      if (reported_mcp_.insert(f).second) fe_->notice(Frontend::Level::Warn, "MCP server " + visible(f));
  const McpText catalog = mcp_catalog(views(mcp_));
  known_mcp_.unread.insert(catalog.defined.begin(), catalog.defined.end());
  return tagged(kToolsTag, catalog.text);
}

std::string Agent::check_mcp(const std::string& name, const Value& input) {
  if (name == "mcp") return mcp_on_demand_ ? mcp_request_problem(input) : "unknown tool: mcp";
  if (!mcp_on_demand_ || !is_mcp_name(name)) return "";
  if (mcp_ && !mcp_->wait([this] { return cancel_->load() || send_now(); }, server_of(name)))
    return "Not run: the user interrupted while its server was connecting.";
  const McpTool* tool = find_tool(mcp_, name);
  if (!tool) return "Not run: there is no MCP tool " + name + " now. Search for one with the mcp tool.";
  if (known_mcp_.defined.count(name)) {
    const std::string problem = mcp_input_problem(*tool, input);
    return problem.empty() ? "" : "Not run: " + problem + ". The tool's definition is:\n" + mcp_definition(*tool);
  }
  const std::string why = "Not run: you hadn't seen " + name + "'s current definition when you made this call. ";
  if (!known_mcp_.unread.insert(name).second) return why + "It is in this reply's results or the latest message.";
  return why + "Here it is. If the call is still right, make it again:\n" + mcp_definition(*tool);
}

ToolResult Agent::find_mcp(const Value& input) {
  const auto interrupted = [this] { return cancel_->load() || send_now(); };
  if (input["action"].as_str() == "describe") {
    const std::string& name = input["tool"].as_str();
    if (mcp_ && is_mcp_name(name)) mcp_->wait(interrupted, server_of(name));
    const McpTool* tool = find_tool(mcp_, name);
    if (!tool) return {"There is no MCP tool " + name + " now. Search for one instead.", true, Value()};
    known_mcp_.unread.insert(name);
    return {mcp_definition(*tool), false, Value()};
  }
  const std::string& server = input["server"].as_str();
  const auto end = after(kMcpSearchMs);
  if (mcp_)
    mcp_->wait([&] { return interrupted() || (server.empty() && std::chrono::steady_clock::now() >= end); }, server);
  const McpText found = mcp_search(views(mcp_), input["query"].as_str(), server);
  known_mcp_.unread.insert(found.defined.begin(), found.defined.end());
  return {found.text, false, Value()};
}

Value Agent::call_from_command(const Value& call) {
  CommandCalls& calls = command_calls_;
  std::string name;
  Value input;
  bool known = false;  // `name` is a tool's, and not just something the command wrote
  const auto refuse = [&](std::string why) {
    if (calls.not_run.size() < kMaxListed) calls.not_run.insert((known ? name : "a tool") + ": " + why);
    why = "Not run: " + why;
    hide_code(why);
    return Value(Object{{"exit", static_cast<int>(kCallNotRun)}, {"err", why}});
  };
  const auto stopped = [&]() -> std::string {
    if (cancel_->load()) return "the user interrupted";
    if (send_now()) return "the user sent a message";
    return calls.declined ? "the user declined an earlier call by this command" : "";
  };

  // The same checks as for a call the model makes itself, in the same order.
  if (!unwrap_mcp("mcp", Value(Object{{"action", "call"}, {"tool", call["tool"]}, {"input", call["input"]}}), name, input))
    return refuse("its name must be an MCP tool's full name, mcp__<server>__<tool>, and its input an object");
  if (const std::string why = stopped(); !why.empty()) return refuse(why);
  if (mcp_ && !mcp_->wait([this] { return cancel_->load() || send_now(); }, server_of(name)))
    return refuse("the user interrupted while its server was connecting");
  const McpTool* tool = find_tool(mcp_, name);
  if (!tool) return refuse("there is no tool with that name now");
  known = true;
  // The command may not show its output to the model, so the definition goes with its result instead.
  if (!known_mcp_.defined.count(name)) {
    calls.undefined.insert(name);
    return refuse("the model hasn't seen its current definition. It gets that with this command's result");
  }
  if (const std::string problem = mcp_input_problem(*tool, input); !problem.empty()) return refuse(problem);

  const std::string id = calls.id + "-" + std::to_string(++calls.count);
  fe_->tool_start(id, name, input);
  const auto show_end = [&](const std::string& text, bool is_error) {
    ToolResult shown{clip_text(text, 2000), is_error, Value()};
    hide_code(shown.text);
    fe_->tool_end(id, name, input, shown);
  };
  const auto traits = classify(name, input);
  std::string ask;
  if (const std::string no = check_call(name, input, ask); !no.empty()) {
    show_end("Not run: " + no, true);
    return refuse(no);
  }
  if (traits.approval || !ask.empty()) {
    std::string feedback;
    const std::string context = "called by: " + calls.command + (ask.empty() ? "" : "\n" + ask);
    const Frontend::Approval approval = fe_->approve(id, name, input, context, feedback);
    if (approval == Frontend::Approval::AllowAlways && ask.empty())
      if (std::string key = always_key(name, input, cfg_.cwd); !key.empty()) always_allow_.insert(key);
    if (approval == Frontend::Approval::Deny && !cancel_->load()) {
      calls.declined = calls.declined || feedback.empty();
      show_end("The user denied this call.", true);
      return refuse(feedback.empty() ? "the user denied it" : "the user denied it and said: " + feedback);
    }
  }
  // What the command has done so far is this turn's too. Saved apart from what the call does.
  if (traits.may_change && !cancel_->load()) save_files("bash " + calls.command, cancel_);
  if (cancel_->load()) {
    show_end("Not run: the user interrupted.", true);
    return refuse("the user interrupted");
  }

  fe_->tool_running(id);
  Value result;
  const ToolResult res = mcp_->call(name, input, *cancel_, &result);
  Answer answer = answer_for(res, result, call["raw"].as_bool());
  if (const std::string notes = notes_on_call(name, input, res); !notes.empty()) add_item(calls.notes, notes, "\n");
  if (traits.may_change) {
    const std::string what = name + " " + tool_summary(name, input);
    save_files(what, nullptr);
    calls.changes.push_back(what.substr(0, 200) + (answer.failed ? " (failed)" : ""));
  }
  auto& [total, failures] = calls.ran[name];
  ++total;
  if (answer.failed) ++failures;

  hide_code(answer.out);
  hide_code(answer.err);
  if (answer.failed) show_end(answer.err.empty() ? "The tool failed." : answer.err, true);
  else show_end(std::to_string(answer.out.size()) + " bytes, for the command", false);
  return Value(Object{{"exit", static_cast<int>(answer.failed ? kCallFailed : kCallOk)},
                      {"out", std::move(answer.out)},
                      {"err", std::move(answer.err)}});
}

std::string Agent::report_calls() {
  const CommandCalls& calls = command_calls_;
  std::string text = tagged(kNoteTag, summarize(calls));

  std::string definitions, left;
  for (const std::string& name : calls.undefined) {
    const McpTool* tool = find_tool(mcp_, name);
    if (!tool) continue;
    const std::string definition = mcp_definition(*tool) + "\n";
    if (!definitions.empty() && definitions.size() + definition.size() > kMaxDefinitions) {
      add_item(left, name);
      continue;
    }
    definitions += definition;
    known_mcp_.unread.insert(name);
  }
  if (!left.empty()) definitions += "Too long to include; describe these with the mcp tool: " + left + "\n";
  if (!definitions.empty())
    add_item(text, tagged(kToolsTag, "Definitions of tools that the command tried to call:\n" + definitions), "\n\n");
  return text;
}

void Agent::shorten(ToolResult& result) {
  const auto cut = [&](std::string& text) {
    if (text.size() <= kMaxResult) return;
    const std::string preview = cfg_.tool_previews && !result.is_error ? json_row_preview(text) : "";
    const std::string path = processes_.keep(text);
    if (!preview.empty() && !path.empty())
      text = preview + "\n[Original JSON: " + path + ". Use jq to select rows or fields without re-running the tool.]";
    else
      text = without_middle(text, path);
  };
  if (!result.content.is_array() || result.content.size() == 0) return cut(result.text);

  // The limit is for all the blocks together. If they are over it, or there are very many, their text
  // becomes one block, which is saved as one file. Images stay, after it.
  auto [all, texts] = joined_text(result.content);
  if (all.size() > kMaxResult || texts > kMaxTextBlocks) {
    cut(all);
    result.content = with_single_text(result.content, std::move(all));
  }
  if (result.text.size() > kMaxResult) result.text = clip_text(result.text, kMaxResult);  // only shown to the user
}

// The tools have to stay as they were saved, or the API may reject earlier thinking. So MCP tools that
// are gone or different now can't be called, and new ones can't be added.
void Agent::check_saved_tools(const Array& mcp_tools) {
  std::map<std::string, const Value*> now;
  for (const Value& t : mcp_tools) now[t["name"].as_str()] = &t;

  std::string gone, changed, added;
  const auto block = [this](std::string& list, const std::string& name, const std::string& why) {
    add_item(list, name);
    broken_[name] = "Not run: " + name + why;
  };
  for (const Value& t : tools_.items()) {
    const std::string& name = t["name"].as_str();
    if (!is_mcp_name(name)) continue;
    const auto it = now.find(name);
    if (it == now.end()) {
      block(gone, name, " isn't available now. Its MCP server isn't running, or no longer has it.");
      continue;
    }
    if (!same(t, *it->second))
      block(changed, name,
            " has changed since this conversation started, so it can't be used here. "
            "The user can start a new conversation to use it.");
    now.erase(it);
  }
  for (const auto& entry : now)
    block(added, entry.first, " was added after this conversation started, so it can't be used here.");

  const auto tell = [this](Frontend::Level level, const char* what, const std::string& names) {
    if (!names.empty()) fe_->notice(level, what + names);
  };
  tell(Frontend::Level::Warn, "not available in this resumed conversation: ", gone);
  tell(Frontend::Level::Warn, "changed since this conversation started, so only new ones can use them: ", changed);
  tell(Frontend::Level::Info, "added since this conversation started, so only new ones can use them: ", added);
}

}  // namespace ax
