// What the model can do with MCP tools, and how their results are kept short.
#include <algorithm>
#include <chrono>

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
  const std::string& status = row["status"].as_str();
  return populated(row["error"]) || populated(row["errors"]) || status == "error" || status == "failed" ||
         status == "failure" || (row["ok"].is_bool() && !row["ok"].as_bool());
}

// The first and last rows and the failed ones, or none if the rows differ in shape or too many failed.
std::vector<size_t> preview_rows(const Value& data) {
  const Object& fields = data.at(0).members();
  if (fields.empty()) return {};
  const auto same_name = [](const json::Member& a, const json::Member& b) { return a.first == b.first; };
  std::vector<size_t> shown{0};
  for (size_t i = 0; i < data.size(); ++i) {
    const Object& columns = data.at(i).members();
    if (!std::equal(fields.begin(), fields.end(), columns.begin(), columns.end(), same_name)) return {};
    if (i > 0 && (i + 1 == data.size() || failed_row(data.at(i)))) shown.push_back(i);
    if (shown.size() > 5) return {};
  }
  return shown;
}

// Copies the chosen rows from the original text: writing parsed JSON out again can round large numeric IDs.
std::string json_row_preview(std::string_view text) {
  if (text.size() <= kMaxResult || text.size() > kMaxPreviewJson) return "";
  const size_t array_start = text.find_first_not_of(" \t\r\n");
  if (array_start == text.npos || text[array_start] != '[') return "";
  Value data;
  if (!json::try_parse(text, data) || data.size() < 8) return "";
  const std::vector<size_t> shown = preview_rows(data);
  if (shown.empty()) return "";

  std::string out = "[JSON preview: " + std::to_string(data.size()) + " rows, showing " + std::to_string(shown.size()) +
                    ". Row numbers are zero-based.]";
  size_t row = 0, selected = 0, start = 0;
  int depth = 0;
  bool quoted = false;
  for (size_t i = array_start + 1; i < text.size(); ++i) {
    const char c = text[i];
    if (quoted && c == '\\') {
      ++i;
      continue;
    }
    if (c == '"') quoted = !quoted;
    if (quoted) continue;
    if (c == '{' || c == '[') {
      if (depth++ == 0) start = i;
    } else if ((c == '}' || c == ']') && --depth == 0) {
      if (row++ != shown[selected]) continue;
      if (out.size() + (i - start + 1) + 32 > kJsonPreviewBytes) return "";
      out += "\nRow " + std::to_string(row - 1) + ": ";
      out.append(text.substr(start, i - start + 1));
      if (++selected == shown.size()) return out;
    }
  }
  return "";
}

// The server's id in mcp__<server>__<tool>.
std::string server_of(const std::string& tool) { return tool.substr(5, tool.find("__", 5) - 5); }

std::vector<McpServerView> views(const McpManager* mcp) { return mcp ? mcp->view() : std::vector<McpServerView>(); }

void add_item(std::string& list, const std::string& item) { list += (list.empty() ? "" : ", ") + item; }

// The tools of a new conversation that are loaded only when the model asks for them.
std::vector<std::string> lazy_tools(const Config& cfg, bool exec_primary) {
  std::vector<std::string> lazy;
  // The first three are in every request unless they run as exec's host calls.
  if (exec_primary) lazy = {"search", "read_file", "bash"};
  lazy.insert(lazy.end(), {"write_file", "edit_file", "process", "web_search", "web_fetch"});
  const auto unavailable = [&](const std::string& name) {
    return (is_web_tool(name) && !cfg.web) || (cfg.policy && !cfg.policy->tools.count(name));
  };
  lazy.erase(std::remove_if(lazy.begin(), lazy.end(), unavailable), lazy.end());
  return lazy;
}

}  // namespace

bool Agent::prepare_tools() {
  if (tools_ready_) return true;
  // Conversations from before there was an `mcp` tool go on using the tools they were saved with.
  mcp_on_demand_ = !resumed_ && mcp_ && !mcp_->empty();
  if (resumed_)
    for (const Value& t : tools_.items()) mcp_on_demand_ = mcp_on_demand_ || t["name"].as_str() == "mcp";
  Array mcp_tools;
  if (mcp_on_demand_) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kMcpWaitMs);
    if (mcp_ && !mcp_->wait([&] { return cancel_->load() || std::chrono::steady_clock::now() >= end; })) {
      if (cancel_->load()) return false;
      std::string names;
      for (const McpServerView& s : mcp_->view())
        if (s.state == McpServerView::Connecting) add_item(names, s.name);
      if (!names.empty()) fe_->notice(Frontend::Level::Info, "still connecting to MCP servers: " + visible(names));
    }
  } else if (mcp_) {
    if (!mcp_->wait_ready(cancel_)) return false;
    for (const auto& f : mcp_->failures()) fe_->notice(Frontend::Level::Warn, "MCP server " + visible(f));
    mcp_tools = mcp_->tool_definitions();
  }
  if (resumed_) {
    if (!mcp_on_demand_) check_saved_tools(mcp_tools);
    if (!prepare_automation(tools_.items_mut())) return false;
  } else {
    Array defs = tool_definitions().items();
    const auto drop_unless = [&defs](auto keep) {
      defs.erase(std::remove_if(defs.begin(), defs.end(), [&](const Value& t) { return !keep(t["name"].as_str()); }),
                 defs.end());
    };
    // A child agent gets only what its role allows.
    if (cfg_.policy) drop_unless([&](const std::string& name) { return cfg_.policy->tools.count(name) > 0; });
    // Exec-primary (--tools exec): search/read_file/bash run as exec host calls, not native tools,
    // so only apply_patch stays eager beside exec and the loader. Needs exec; without it, core mode.
    const bool exec_primary = cfg_.exec_tools && offers_exec(cfg_);
    if (exec_primary) drop_unless([](const std::string& name) { return name == "apply_patch"; });
    if (!prepare_automation(defs)) return false;
    if (offers_exec(cfg_)) defs.push_back(exec_tool_definition(cfg_));
    // On-demand tools ride the `tools` loader instead of every request (see tools.hpp).
    const std::vector<std::string> lazy = lazy_tools(cfg_, exec_primary);
    if (!lazy.empty()) defs.push_back(loader_tool_definition(lazy, exec_primary));
    if (mcp_on_demand_) defs.push_back(mcp_tool_definition());
    if (wakes_) defs.push_back(WakeHub::tool_definition());
    if (cfg_.team && !cfg_.policy) defs.push_back(task_tool_definition(*cfg_.team));
    tools_ = Value(std::move(defs));
  }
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
  if (name == "mcp") {
    if (!mcp_on_demand_) return "unknown tool: mcp";
    const std::string& action = input["action"].as_str();
    if (action == "search") return "";
    if (action == "describe") return input["tool"].as_str().empty() ? "\"tool\" must be the tool's full name" : "";
    if (action != "call") return "\"action\" must be search, describe or call";
    return "Not run: \"tool\" must be an MCP tool's full name, mcp__<server>__<tool>, and \"input\" must be an object";
  }
  if (!mcp_on_demand_ || name.rfind("mcp__", 0) != 0) return "";
  if (mcp_ && !mcp_->wait([this] { return cancel_->load() || send_now(); }, server_of(name)))
    return "Not run: the user interrupted while its server was connecting.";
  const McpTool* tool = mcp_ ? mcp_->find(name) : nullptr;
  if (!tool) return "Not run: there is no MCP tool " + name + " now. Search for one with the mcp tool.";
  if (!known_mcp_.defined.count(name)) {
    const std::string why = "Not run: you hadn't seen " + name + "'s current definition when you made this call. ";
    if (!known_mcp_.unread.insert(name).second) return why + "It is in this reply's results or the latest message.";
    return why + "Here it is. If the call is still right, make it again:\n" + mcp_definition(*tool);
  }
  const std::string problem = mcp_input_problem(*tool, input);
  return problem.empty() ? "" : "Not run: " + problem + ". The tool's definition is:\n" + mcp_definition(*tool);
}

ToolResult Agent::find_mcp(const Value& input) {
  if (input["action"].as_str() == "describe") {
    const std::string& name = input["tool"].as_str();
    if (mcp_ && name.rfind("mcp__", 0) == 0)
      mcp_->wait([this] { return cancel_->load() || send_now(); }, server_of(name));
    const McpTool* tool = mcp_ ? mcp_->find(name) : nullptr;
    if (!tool) return {"There is no MCP tool " + name + " now. Search for one instead.", true, Value()};
    known_mcp_.unread.insert(name);
    return {mcp_definition(*tool), false, Value()};
  }
  const std::string& server = input["server"].as_str();
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kMcpSearchMs);
  if (mcp_)
    mcp_->wait([&] {
      return cancel_->load() || send_now() || (server.empty() && std::chrono::steady_clock::now() >= end);
    }, server);
  const McpText found = mcp_search(views(mcp_), input["query"].as_str(), server);
  known_mcp_.unread.insert(found.defined.begin(), found.defined.end());
  return {found.text, false, Value()};
}

Value Agent::call_from_command(const Value& call) {
  CommandCalls& calls = command_calls_;
  std::string name;
  Value input;
  bool known = false;  // `name` is a tool's, and not just something the command wrote
  auto refuse = [&](std::string why) {
    if (calls.not_run.size() < kMaxListed) calls.not_run.insert((known ? name : "a tool") + ": " + why);
    why = "Not run: " + why;
    hide_code(why);
    return Value(Object{{"exit", static_cast<int>(kCallNotRun)}, {"err", why}});
  };
  auto stopped = [&]() -> std::string {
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
  const McpTool* tool = mcp_ ? mcp_->find(name) : nullptr;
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
  auto end = [&](const std::string& text, bool is_error) {
    ToolResult shown{clip_text(text, 2000), is_error, Value()};
    hide_code(shown.text);
    fe_->tool_end(id, name, input, shown);
  };
  const auto traits = classify(name, input);
  std::string ask;
  if (const std::string no = check_call(name, input, ask); !no.empty()) {
    end("Not run: " + no, true);
    return refuse(no);
  }
  if (traits.approval || !ask.empty()) {
    std::string feedback;
    const Frontend::Approval a = fe_->approve(id, name, input, "called by: " + calls.command + (ask.empty() ? "" : "\n" + ask), feedback);
    if (a == Frontend::Approval::AllowAlways && ask.empty())
      if (std::string key = always_key(name, input, cfg_.cwd); !key.empty()) always_allow_.insert(key);
    if (a == Frontend::Approval::Deny && !cancel_->load()) {
      const std::string why = feedback.empty() ? "the user denied it" : "the user denied it and said: " + feedback;
      calls.declined = calls.declined || feedback.empty();
      end("The user denied this call.", true);
      return refuse(why);
    }
  }
  const bool may_change = traits.may_change;
  // What the command has done so far is this turn's too. Saved apart from what the call does.
  if (may_change && !cancel_->load()) save_files("bash " + calls.command, cancel_);
  if (cancel_->load()) {
    end("Not run: the user interrupted.", true);
    return refuse("the user interrupted");
  }
  fe_->tool_running(id);
  Value result;
  const ToolResult res = mcp_->call(name, input, *cancel_, &result);
  const bool failed = res.is_error || !result.is_object();
  if (const std::string notes = notes_on_call(name, input, res); !notes.empty()) calls.notes += (calls.notes.empty() ? "" : "\n") + notes;
  if (may_change) {
    const std::string what = name + " " + tool_summary(name, input);
    save_files(what, nullptr);
    calls.changes.push_back(what.substr(0, 200) + (failed ? " (failed)" : ""));
  }
  auto& ran = calls.ran[name];
  ++ran.first;
  if (failed) ++ran.second;

  std::string out, err;
  if (!result.is_object()) {
    err = res.text;
  } else if (call["raw"].as_bool()) {
    out = result.dump();
  } else {
    out = mcp_data(result, err);
    if (failed) err = out + (out.empty() || err.empty() ? "" : "\n") + err, out.clear();
    if (failed && err.empty()) err = "The tool failed.";
  }
  hide_code(out);
  hide_code(err);
  end(failed ? (err.empty() ? "The tool failed." : err) : std::to_string(out.size()) + " bytes, for the command", failed);
  return Value(Object{{"exit", static_cast<int>(failed ? kCallFailed : kCallOk)}, {"out", std::move(out)}, {"err", std::move(err)}});
}

std::string Agent::report_calls() {
  const CommandCalls& calls = command_calls_;
  std::string ran, text;
  size_t listed = 0;
  for (const auto& [name, times] : calls.ran) {
    if (++listed > kMaxListed) break;
    ran += (ran.empty() ? "" : ", ") + name + " (" + std::to_string(times.first) + (times.first == 1 ? " call" : " calls") +
           (times.second ? ", " + std::to_string(times.second) + " failed" : "") + ")";
  }
  if (calls.ran.size() > kMaxListed) ran += ", and " + std::to_string(calls.ran.size() - kMaxListed) + " more";
  if (!ran.empty()) text = "MCP tools this command called: " + ran;
  if (!calls.not_run.empty()) {
    text += std::string(text.empty() ? "" : "\n") + "MCP calls by this command that weren't run:";
    for (const std::string& why : calls.not_run) text += "\n- " + why;
  }
  if (!calls.notes.empty()) text += (text.empty() ? "" : "\n") + calls.notes;
  text = tagged(kNoteTag, text);

  std::string definitions, left;
  for (const std::string& name : calls.undefined) {
    const McpTool* tool = mcp_ ? mcp_->find(name) : nullptr;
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
    text += (text.empty() ? "" : "\n\n") + tagged(kToolsTag, "Definitions of tools that the command tried to call:\n" + definitions);
  return text;
}

void Agent::shorten(ToolResult& result) {
  auto cut = [&](std::string& text) {
    if (text.size() <= kMaxResult) return;
    const std::string preview = cfg_.tool_previews && !result.is_error ? json_row_preview(text) : "";
    const std::string path = processes_.keep(text);
    if (!preview.empty() && !path.empty()) {
      text = preview + "\n[Original JSON: " + path + ". Use jq to select rows or fields without re-running the tool.]";
      return;
    }
    size_t tail = text.size() - kMaxResult / 2;
    while (tail < text.size() && (static_cast<unsigned char>(text[tail]) & 0xC0) == 0x80) ++tail;
    const std::string head = clip_text(text, kMaxResult / 2);
    text = head + "\n[... " + std::to_string(tail - head.size()) + " bytes left out" +
           (path.empty() ? "; they couldn't be saved" : ". All of it is in " + path + ": search it, or read part of it") + " ...]\n" +
           text.substr(tail);
  };
  if (!result.content.is_array() || result.content.size() == 0) return cut(result.text);

  // The limit is for all the blocks together. If they are over it, or there are very many, their text
  // becomes one block, which is saved as one file. Images stay, after it.
  std::string all;
  size_t texts = 0;
  for (const Value& b : result.content.items())
    if (const Value* text = b.find("text"); text && text->is_string()) all += (texts++ ? "\n" : "") + text->as_str();
  if (all.size() > kMaxResult || texts > kMaxTextBlocks) {
    cut(all);
    Array blocks = {Value(Object{{"type", "text"}, {"text", std::move(all)}})};
    for (const Value& b : result.content.items())
      if (const Value* text = b.find("text"); !text || !text->is_string()) blocks.push_back(b);
    result.content = Value(std::move(blocks));
  }
  if (result.text.size() > kMaxResult) result.text = clip_text(result.text, kMaxResult);  // only shown to the user
}

// The tools have to stay as they were saved, or the API may reject earlier thinking. So MCP tools that
// are gone or different now can't be called, and new ones can't be added.
void Agent::check_saved_tools(const Array& mcp_tools) {
  std::map<std::string, const Value*> now;
  for (const Value& t : mcp_tools) now[t["name"].as_str()] = &t;
  std::string gone, changed, added;
  for (const Value& t : tools_.items()) {
    const std::string& name = t["name"].as_str();
    if (name.rfind("mcp__", 0) != 0) continue;
    const auto it = now.find(name);
    if (it == now.end()) {
      add_item(gone, name);
      broken_[name] = "Not run: " + name + " isn't available now. Its MCP server isn't running, or no longer has it.";
    } else if (!same(t, *it->second)) {
      add_item(changed, name);
      broken_[name] = "Not run: " + name + " has changed since this conversation started, so it can't be used here. "
                      "The user can start a new conversation to use it.";
    }
    if (it != now.end()) now.erase(it);
  }
  for (const auto& entry : now) {
    add_item(added, entry.first);
    broken_[entry.first] = "Not run: " + entry.first + " was added after this conversation started, so it can't be used here.";
  }
  if (!gone.empty())
    fe_->notice(Frontend::Level::Warn, "not available in this resumed conversation: " + gone);
  if (!changed.empty())
    fe_->notice(Frontend::Level::Warn, "changed since this conversation started, so only new ones can use them: " + changed);
  if (!added.empty())
    fe_->notice(Frontend::Level::Info, "added since this conversation started, so only new ones can use them: " + added);
}

}  // namespace ax
