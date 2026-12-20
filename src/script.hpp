// Scripts for the exec tool: JavaScript that composes pikachu's tools, so the model can do several dependent
// steps (patch, then build, then test) in one call, the way Codex's exec tool does. The engine (QuickJS) has
// no file system, network or processes: a script reaches the machine only through `host.call`, so every
// step keeps its approval, undo and feedback.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "json.hpp"

namespace ax {

struct ScriptTool {
  std::string name, description;
  std::string primary;  // the parameter a plain string argument fills, e.g. bash's command; "" if none
};

struct ScriptHost {
  std::vector<ScriptTool> tools;  // tools.<name>(input), plus their aliases in `aliases`
  std::vector<std::pair<std::string, std::string>> aliases;  // alias -> tool, for names models know from elsewhere
  // Runs one tool. Returns what the script gets. Set `abort` to end the whole script with that message,
  // e.g. when the user declined a call.
  std::function<json::Value(const std::string& tool, const json::Value& input, std::string& abort)> call;
  // Optional. Queue a safe read alongside preceding reads in the same JavaScript job.
  // call() still consumes each result in order, before any other operation can run.
  std::function<bool(const std::string&, const json::Value&, size_t preceding)> queue_read;
  std::function<bool()> cancelled;  // the user interrupted
  json::Object* store = nullptr;    // store()/load(), kept between scripts
};

struct ScriptLimits {
  long cpu_ms = 30000;               // JavaScript's own running time, not counting tools or timers
  long wait_ms = 600000;             // the most a script may wait on timers in all
  size_t memory_bytes = 256u << 20;
  size_t output_chars = 40000;       // text() beyond this is dropped, and the result says so
};

struct ScriptOutcome {
  std::string output;  // what text() gave, one item per line
  std::string error;   // why the script failed; "" if it ran to the end or called exit()
};

// Whether this build has an engine; without one run_script always fails.
bool script_engine_available();
ScriptOutcome run_script(const std::string& code, ScriptHost& host, const ScriptLimits& limits = {});

}  // namespace ax
