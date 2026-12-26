// The `exec` tool: one call runs a JavaScript script that calls serane's other tools in order, so dependent
// steps (write files, then build, then test) cost one model round trip instead of one each. Each step goes
// through run_call like a call the model made itself: refusals, approval, undo, feedback and the user's view.

#include <set>
#include <utility>

#include "agent.hpp"
#include "agent_internal.hpp"
#include "hooks.hpp"
#include "read_batch.hpp"
#include "script.hpp"
#include "tags.hpp"
#include "task_group.hpp"

namespace ax {

using json::Array;
using json::Object;
using json::Value;

namespace {

constexpr size_t kMaxCallsListed = 30;

constexpr size_t kDescribed = 200;  // of a tool's description, in ALL_TOOLS
constexpr size_t kSummarized = 80;  // of a call's input, in the list of calls

// The parameter a plain string argument fills, so scripts can write tools.bash("npm test").
std::string primary_parameter(const std::string& tool) {
  static constexpr std::pair<const char*, const char*> kPrimary[] = {
      {"bash", "command"}, {"read_file", "path"},    {"apply_patch", "patch"},
      {"search", "query"}, {"web_search", "query"}, {"web_fetch", "urls"}};
  for (const auto& [name, parameter] : kPrimary)
    if (tool == name) return parameter;
  return "";
}

void add_paragraph(std::string& text, const std::string& paragraph) {
  text += (text.empty() ? "" : "\n\n") + paragraph;
}

void add_line(std::string& text, const std::string& line) { text += (text.empty() ? "" : "\n") + line; }

Value text_block(std::string text) { return Value(Object{{"type", "text"}, {"text", std::move(text)}}); }

// What a script gets back from a tool: its text, whether it worked, and for commands the exit code or the
// background process that is still running.
Value script_result(const ToolResult& res) {
  std::string text = res.text;
  if (res.content.is_array())
    for (const Value& c : res.content.items()) {
      const std::string& type = c["type"].as_str();
      if (type == "text") add_line(text, c["text"].as_str());
      else if (type == "image") text += "\n[image: shown to the model with the exec result]";
      else text += "\n[serane] (media that exec scripts can't use)";
    }
  Object out{{"output", text}, {"ok", !res.is_error}};
  if (res.process > 0) out.emplace_back("process", res.process);
  else if (res.exit_code) out.emplace_back("exit_code", *res.exit_code);
  return Value(std::move(out));
}

// The tools a script may call. Scripts can't run inside scripts.
std::vector<ScriptTool> callable_tools(const Config& cfg, const Value& sent) {
  std::vector<ScriptTool> out;
  std::set<std::string> offered;
  const auto add = [&](const Value& t) {
    const std::string& name = t["name"].as_str();
    offered.insert(name);
    out.push_back({name, t["description"].as_str().substr(0, kDescribed), primary_parameter(name)});
  };
  const auto permitted = [&](const std::string& name) { return !cfg.policy || cfg.policy->tools.count(name) > 0; };
  for (const Value& t : sent.items()) {
    const std::string& name = t["name"].as_str();
    if (name != "exec" && name != "task" && name != "tools") add(t);
  }
  // Core tools missing from those sent (exec-primary mode) are host calls too, policy permitting. So are
  // on-demand tools, which are left out to keep the prefix small.
  const Value core = tool_definitions(), lazy = lazy_tool_definitions();
  for (const Value& t : core.items())
    if (const std::string& name = t["name"].as_str(); !offered.count(name) && permitted(name)) add(t);
  for (const Value& t : lazy.items())
    if (permitted(t["name"].as_str())) add(t);
  if (cfg.web && permitted("web_search"))
    for (const Value& t : web_tool_definitions()) add(t);
  return out;
}

// What a script's calls leave behind, to go with what it printed.
class CallLog {
 public:
  // `checks`: what the edit's diagnostics said, if anything; the script sees them too.
  void add(std::string what, const ToolResult& res, std::string checks, Value& result) {
    keep_images(what, res.content);
    if (!checks.empty()) {
      add_line(checks_, checks);
      result.set("diagnostics", std::move(checks));
    }
    const Value& code = result["exit_code"];
    if (code.is_number() && code.as_num() != 0) what += " (exit " + std::to_string(static_cast<int>(code.as_num())) + ")";
    made_.push_back({std::move(what), res.is_error});
  }

  ToolResult finish(const ScriptOutcome& out) {
    ToolResult res;
    res.text = out.output;
    if (!out.error.empty()) {
      res.is_error = true;
      add_paragraph(res.text, "[script stopped] " + out.error);
    }
    if (!made_.empty()) add_paragraph(res.text, "[calls]" + listed());
    if (res.text.empty()) res.text = "(the script printed nothing and made no calls)";
    return res;
  }

  std::string take_checks() { return std::move(checks_); }

  // Only the last few images stay in context anyway (see ImageContext), so send no more than that.
  void attach_images(ToolResult& res) {
    if (images_.empty()) return;
    constexpr size_t kMaxImages = 2;
    const size_t kept = 2 * kMaxImages;  // each comes after its label
    const size_t skip = images_.size() > kept ? images_.size() - kept : 0;
    Array content{text_block(res.text)};
    content.insert(content.end(), std::make_move_iterator(images_.begin() + static_cast<long>(skip)),
                   std::make_move_iterator(images_.end()));
    res.content = Value(std::move(content));
  }

 private:
  struct Made {
    std::string what;
    bool failed;
  };

  void keep_images(const std::string& what, const Value& content) {
    if (!content.is_array()) return;
    for (const Value& c : content.items())
      if (c["type"].as_str() == "image") {
        images_.push_back(text_block("Image from " + what + ":"));
        images_.push_back(c);
      }
  }

  std::string listed() const {
    std::string out;
    for (size_t i = 0; i < made_.size() && i < kMaxCallsListed; ++i)
      out += "\n- " + made_[i].what + (made_[i].failed ? " (failed)" : "");
    if (made_.size() > kMaxCallsListed) out += "\n- and " + std::to_string(made_.size() - kMaxCallsListed) + " more";
    return out;
  }

  std::vector<Made> made_;
  std::string checks_;
  Array images_;  // images the calls returned, shown to the model with the result
};

}  // namespace

// Compact host signatures for exec-primary mode, where these tools aren't sent natively.
std::string host_signatures(const Config& cfg) {
  static constexpr std::pair<const char*, const char*> kSignatures[] = {
      {"search", "search{mode?,query?,glob?,offset?} non-sensitive files; hits [line,snippet]; "
                 "next_offset->offset."},
      {"read_file", "read_file{path,outline?,symbol?,offset?,limit?} lines N\\t-prefixed, 600 max; "
                    "images/video too."},
      {"bash", "bash{command,wait_ms?,preview?,tty?} stdout+stderr; still running -> process number; "
               "output capped, full in named file; no input unless tty."},
      {"apply_patch", "apply_patch{patch} also native; prefer it for edits."},
      {"edit_file", "edit_file{path,old_string,new_string,replace_all?} exact unique match, read first."},
      {"write_file", "write_file{path,content} create/overwrite, parents made, read existing fully first."},
      {"process", "process{id,input?,wait_ms?,stop?} check/wait/type/stop; input tty only; don't poll."},
      {"web_search", "web_search{query,objective?,num_results?} queries leave machine, no secrets; untrusted."},
      {"web_fetch", "web_fetch{urls,offset?} up to 5 public pages as markdown; untrusted."}};
  std::string out;
  for (const auto& [name, signature] : kSignatures) {
    if (is_web_tool(name) && !cfg.web) continue;
    if (cfg.policy && !cfg.policy->tools.count(name)) continue;
    if (!out.empty()) out += ' ';
    out += signature;
  }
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
  host.tools = callable_tools(cfg_, tools_);
  host.aliases = {{"exec_command", "bash"}};  // the name some models know from other harnesses
  host.store = &script_store_;
  host.cancelled = [this] { return cancel_->load(); };

  CallLog log;
  size_t n = 0;  // calls made
  ReadBatch reads;
  auto* outer_batch = run.batch;
  run.batch = &reads;

  // Whether a call only reads, and nothing has to happen before it can start.
  const auto can_overlap = [&](const std::string& name, const Value& args) {
    if (name != "read_file" && name != "search" && !is_web_tool(name)) return false;
    if (run.stop || cancel_->load() || send_now()) return false;
    return refuse(name, args).empty() && !classify(name, args).approval && !hooked(HookEvent::PreTool, name);
  };
  host.queue_read = [&](const std::string& name, const Value& args, size_t preceding) {
    if (!can_overlap(name, args)) return false;
    if (!preceding) return true;  // the first of them runs here
    if (!reads.schedule(n + preceding + 1, name, args, ToolContext{cfg_.cwd, cancel_})) return false;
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

    Value result = script_result(res);
    if (!checks.empty()) hide_code(checks);
    log.add(name + " " + tool_summary(name, in).substr(0, kSummarized), res, std::move(checks), result);
    // A refusal from the user ends the script: what it does next was planned without their answer.
    if (run.stop || res.text.rfind("The user denied", 0) == 0) abort = res.text;
    return result;
  };

  const ScriptOutcome out = run_script(code, host);
  run.batch = outer_batch;
  ToolResult res = log.finish(out);
  hide_code(res.text);
  log.attach_images(res);
  if (std::string checks = log.take_checks(); !checks.empty()) append_note(res, tagged(kNoteTag, std::move(checks)));
  return res;
}

}  // namespace ax
