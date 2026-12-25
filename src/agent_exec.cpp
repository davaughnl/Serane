// The `exec` tool: one call runs a JavaScript script that calls serane's other tools in order, so dependent
// steps (write files, then build, then test) cost one model round trip instead of one each. Each step goes
// through run_call like a call the model made itself: refusals, approval, undo, feedback and the user's view.

#include "agent.hpp"
#include "agent_internal.hpp"
#include "hooks.hpp"
#include "script.hpp"
#include "read_batch.hpp"
#include "tags.hpp"
#include "task_group.hpp"

#include <algorithm>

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
      else text += "\n[serane] (media that exec scripts can't use)";
    }
  Object out{{"output", text}, {"ok", !res.is_error}};
  if (res.process > 0) out.emplace_back("process", res.process);
  else if (res.exit_code) out.emplace_back("exit_code", *res.exit_code);
  return Value(std::move(out));
}

}  // namespace

// Compact host signatures for exec-primary mode, where these tools aren't sent natively.
std::string host_signatures(const Config& cfg) {
  auto allowed = [&](const char* name) {
    if (is_web_tool(name) && !cfg.web) return false;
    return !cfg.policy || cfg.policy->tools.count(name);
  };
  std::string out;
  auto add = [&](const char* name, const char* sig) {
    if (allowed(name)) out += std::string(out.empty() ? "" : " ") + sig;
  };
  add("search", "search{mode?,query?,glob?,offset?} non-sensitive files; hits [line,snippet]; "
                "next_offset->offset.");
  add("read_file", "read_file{path,outline?,symbol?,offset?,limit?} lines N\\t-prefixed, 600 max; "
                   "images/video too.");
  add("bash", "bash{command,wait_ms?,preview?,tty?} stdout+stderr; still running -> process number; "
              "output capped, full in named file; no input unless tty.");
  add("apply_patch", "apply_patch{patch} also native; prefer it for edits.");
  add("edit_file", "edit_file{path,old_string,new_string,replace_all?} exact unique match, read first.");
  add("write_file", "write_file{path,content} create/overwrite, parents made, read existing fully first.");
  add("process", "process{id,input?,wait_ms?,stop?} check/wait/type/stop; input tty only; don't poll.");
  add("web_search", "web_search{query,objective?,num_results?} queries leave machine, no secrets; untrusted.");
  add("web_fetch", "web_fetch{urls,offset?} up to 5 public pages as markdown; untrusted.");
  return out;
}

Value exec_tool_definition(const Config& cfg) {
  const std::string sigs = cfg.exec_tools ? host_signatures(cfg) : "";
  return Value(Object{
      {"name", "exec"},
      {"description",
       std::string("Run JavaScript (async body; top-level await) calling other tools in order; Promise.all "
                   "overlaps independent read_file/search. Calls approved/undoable as your own.\n") +
           (sigs.empty() ? "" : "tools.*: " + sigs + "\n") +
       "- tools.<name>(input) returns {output, ok}; bash adds exit_code, or process if still running. "
       "bash/read_file/apply_patch/search also take a plain string: tools.bash(\"npm test\").\n"
       "- text(...values) prints output; edit diagnostics auto-included (result.diagnostics). Print only "
       "what's needed.\n"
       "- store(key, value)/load(key) keep JSON across exec calls. exit() ends early.\n"
       "- No require/fs/network/process: machine only via tools.\n"
       "E.g. const r=await tools.bash(\"npm test\"); text(r.ok?\"pass\":r.output);"},
      {"eager_input_streaming", true},
      {"input_schema",
       Value(Object{{"type", "object"},
                    {"properties", Value(Object{{"code", Value(Object{{"type", "string"}})}})},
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
    if (name == "exec" || name == "task" || name == "tools") continue;  // no scripts inside scripts
    host.tools.push_back({name, t["description"].as_str().substr(0, 200), primary_parameter(name)});
  }
  // Core tools missing from tools_ (exec-primary mode) are host calls too, policy permitting.
  {
    std::vector<std::string> have;
    for (const auto& t : host.tools) have.push_back(t.name);
    const Value core = tool_definitions();
    for (const Value& t : core.items()) {
      const std::string& name = t["name"].as_str();
      if (std::find(have.begin(), have.end(), name) != have.end()) continue;
      if (cfg_.policy && !cfg_.policy->tools.count(name)) continue;
      host.tools.push_back({name, t["description"].as_str().substr(0, 200), primary_parameter(name)});
    }
  }
  // On-demand tools aren't in tools_ (that keeps the prefix small), but scripts can call them.
  const Value lazy = lazy_tool_definitions();
  for (const Value& t : lazy.items()) {
    const std::string& name = t["name"].as_str();
    if (cfg_.policy && !cfg_.policy->tools.count(name)) continue;
    host.tools.push_back({name, t["description"].as_str().substr(0, 200), primary_parameter(name)});
  }
  if (cfg_.web && (!cfg_.policy || cfg_.policy->tools.count("web_search")))
    for (const Value& t : web_tool_definitions())
      host.tools.push_back({t["name"].as_str(), t["description"].as_str().substr(0, 200),
                            primary_parameter(t["name"].as_str())});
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
