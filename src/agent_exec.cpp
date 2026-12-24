// The `exec` tool: one call runs a JavaScript script that calls pikachu's other tools in order, so dependent
// steps (write files, then build, then test) cost one model round trip instead of one each. Each step goes
// through run_call like a call the model made itself: refusals, approval, undo, feedback and the user's view.

#include "agent.hpp"
#include "agent_internal.hpp"
#include "hooks.hpp"
#include "script.hpp"
#include "read_batch.hpp"
#include "tags.hpp"
#include "task_group.hpp"

namespace ax {

using json::Array;
using json::Object;
using json::Value;

namespace {

constexpr size_t kMaxCallsListed = 30;

// The parameter a plain string argument fills, so scripts can write tools.bash("npm test").
std::string primary_parameter(const std::string& tool) {
  if (tool == "bash") return "command";
  if (tool == "read_file") return "path";
  if (tool == "apply_patch") return "patch";
  if (tool == "search" || tool == "web_search") return "query";
  if (tool == "web_fetch") return "urls";
  return "";
}

// What a script gets back from a tool: its text, whether it worked, and for commands the exit code or the
// background process that is still running.
Value script_result(const ToolResult& res) {
  std::string text = res.text;
  if (res.content.is_array())
    for (const Value& c : res.content.items()) {
      if (c["type"].as_str() == "text") text += (text.empty() ? "" : "\n") + c["text"].as_str();
      else if (c["type"].as_str() == "image") text += "\n[image: shown to the model with the exec result]";
      else text += "\n[pikachu] (media that exec scripts can't use)";
    }
  Object out{{"output", text}, {"ok", !res.is_error}};
  if (res.process > 0) out.emplace_back("process", res.process);
  else if (res.exit_code) out.emplace_back("exit_code", *res.exit_code);
  return Value(std::move(out));
}

}  // namespace

Value exec_tool_definition() {
  return Value(Object{
      {"name", "exec"},
      {"description",
       "Run a JavaScript script (an async function body; top-level await works) that calls your other tools in "
       "order. Promise.all can overlap independent read_file and search calls. Each call is "
       "approved and undoable as if you made it yourself.\n"
       "- tools.<name>(input) returns {output, ok}; bash also gives exit_code, or process if it is still running. "
       "bash, read_file, apply_patch and search also take a plain string: tools.bash(\"npm test\").\n"
       "- text(...values) returns output alongside the call list. Edit diagnostics are included automatically "
       "and available as result.diagnostics when present. Print only what you need.\n"
       "- store(key, value) and load(key) keep JSON values for later exec calls. exit() ends the script early.\n"
       "- There is no require, fs, network or process: the machine is reached only through tools.\n"
       "Example: const r = await tools.bash(\"npm test\"); text(r.ok ? \"tests pass\" : r.output);"},
      {"eager_input_streaming", true},
      {"input_schema",
       Value(Object{{"type", "object"},
                    {"properties", Value(Object{{"code", Value(Object{{"type", "string"}, {"description", "The script"}})}})},
                    {"required", Value(Array{"code"})}})},
  });
}

bool offers_exec(const Config& cfg) {
  return script_engine_available() && (!cfg.policy || cfg.policy->tools.count("exec"));
}

ToolResult Agent::run_exec(const std::string& id, const Value& input, CallRun& run) {
  const std::string& code = input["code"].as_str();
  if (code.empty()) return {"\"code\" must be a script", true, Value()};

  ScriptHost host;
  for (const Value& t : tools_.items()) {
    const std::string& name = t["name"].as_str();
    if (name == "exec" || name == "task") continue;  // no scripts inside scripts; team tasks need the model's turn
    host.tools.push_back({name, t["description"].as_str().substr(0, 200), primary_parameter(name)});
  }
  host.aliases = {{"exec_command", "bash"}};  // the name some models know from other harnesses
  host.store = &script_store_;
  host.cancelled = [this] { return cancel_->load(); };

  struct Made {
    std::string what;
    bool failed;
  };
  std::vector<Made> made;
  std::string script_checks;
  Array images;  // images the script's calls returned, shown to the model with the result
  size_t n = 0;
  ReadBatch reads;
  auto* outer_batch = run.batch;
  run.batch = &reads;
  host.queue_read = [&](const std::string& name, const Value& input, size_t preceding) {
    if ((name != "read_file" && name != "search" && !is_web_tool(name)) || run.stop || cancel_->load() || send_now() ||
        !refuse(name, input).empty() || classify(name, input).approval || hooked(HookEvent::PreTool, name)) return false;
    if (!preceding) return true;
    if (!reads.schedule(n + preceding + 1, name, input, ToolContext{cfg_.cwd, cancel_})) return false;
    ++parallel_reads_;
    return true;
  };
  host.call = [&](const std::string& tool, const Value& args, std::string& abort) -> Value {
    if (run.stop) {
      abort = "Stopped: the user interrupted or declined an earlier call.";
      return Value();
    }
    const std::string sub = id + ":" + std::to_string(++n);
    std::string mcp_name;
    Value mcp_input;
    const bool unwrapped = unwrap_mcp(tool, args, mcp_name, mcp_input);
    const std::string& name = unwrapped ? mcp_name : tool;
    const Value& in = unwrapped ? mcp_input : args;
    fe_->tool_start(sub, name, in);
    std::string checks;
    ToolResult res = run_call(sub, name, in, run, n, {}, &checks);
    ToolResult shown = res;
    shown.text = untagged(std::move(shown.text));
    fe_->tool_end(sub, name, in, shown);
    std::string what = name + " " + tool_summary(name, in).substr(0, 80);
    Value result = script_result(res);
    if (res.content.is_array())
      for (const Value& c : res.content.items())
        if (c["type"].as_str() == "image") {
          images.push_back(Value(Object{{"type", "text"}, {"text", "Image from " + what + ":"}}));
          images.push_back(c);
        }
    if (!checks.empty()) {
      hide_code(checks);
      script_checks += (script_checks.empty() ? "" : "\n") + checks;
      result.set("diagnostics", std::move(checks));
    }
    if (result["exit_code"].is_number() && result["exit_code"].as_num() != 0)
      what += " (exit " + std::to_string(static_cast<int>(result["exit_code"].as_num())) + ")";
    made.push_back({what, res.is_error});
    // A refusal from the user ends the script: what it does next was planned without their answer.
    if (run.stop || res.text.rfind("The user denied", 0) == 0) abort = res.text;
    return result;
  };

  ScriptOutcome out = run_script(code, host);
  run.batch = outer_batch;
  ToolResult res;
  res.text = out.output;
  if (!out.error.empty()) {
    res.is_error = true;
    res.text += (res.text.empty() ? "" : "\n\n") + std::string("[script stopped] ") + out.error;
  }
  if (!made.empty()) {
    std::string list;
    for (size_t i = 0; i < made.size() && i < kMaxCallsListed; ++i)
      list += "\n- " + made[i].what + (made[i].failed ? " (failed)" : "");
    if (made.size() > kMaxCallsListed) list += "\n- and " + std::to_string(made.size() - kMaxCallsListed) + " more";
    res.text += (res.text.empty() ? "" : "\n\n") + std::string("[calls]") + list;
  }
  if (res.text.empty()) res.text = "(the script printed nothing and made no calls)";
  hide_code(res.text);
  if (!images.empty()) {
    // Only the last few images stay in context anyway (see ImageContext), so send no more than that.
    constexpr size_t kMaxImages = 2;
    const size_t skip = images.size() > 2 * kMaxImages ? images.size() - 2 * kMaxImages : 0;
    Array content{Value(Object{{"type", "text"}, {"text", res.text}})};
    content.insert(content.end(), std::make_move_iterator(images.begin() + static_cast<long>(skip)),
                   std::make_move_iterator(images.end()));
    res.content = Value(std::move(content));
  }
  if (!script_checks.empty()) append_note(res, tagged(kNoteTag, std::move(script_checks)));
  return res;
}

}  // namespace ax
