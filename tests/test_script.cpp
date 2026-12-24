// exec scripts: calling tools in order, text(), store/load across scripts, errors, limits and aborts.
#include <cstdio>
#include <string>
#include <vector>

#include "script.hpp"

using namespace ax;

namespace {
int failures = 0;

void expect(bool ok, const std::string& what) {
  if (!ok) std::fprintf(stderr, "FAIL: %s\n", what.c_str()), ++failures;
}

bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

struct Fake {
  std::vector<std::string> calls;  // "tool input-json"
  json::Object store;
  bool cancel = false;
  std::string abort_on;  // a tool whose call ends the script
  ScriptHost host() {
    ScriptHost h;
    h.tools = {{"bash", "Run a command", "command"}, {"apply_patch", "Patch files", "patch"}, {"search", "Search", "query"},
               {"mcp__srv__ping", "Ping", ""}};
    h.aliases = {{"exec_command", "bash"}};
    h.store = &store;
    h.cancelled = [this] { return cancel; };
    h.call = [this](const std::string& tool, const json::Value& in, std::string& abort) {
      calls.push_back(tool + " " + in.dump());
      if (tool == abort_on) abort = "The user denied this tool call.";
      const bool fail = in["command"].as_str() == "false";
      return json::Value(json::Object{{"output", fail ? "boom" : "ran " + tool}, {"ok", !fail}, {"exit_code", fail ? 1 : 0}});
    };
    return h;
  }
};

void calls_in_order() {
  Fake f;
  ScriptHost h = f.host();
  ScriptOutcome out = run_script(
      "await tools.apply_patch('*** Begin Patch\\n*** End Patch');\n"
      "const r = await tools.bash('false');\n"
      "if (!r.ok) text('failed with', r.exit_code, r.output);\n"
      "const s = await tools.exec_command({command: 'ls', wait_ms: 5});\n"
      "text(s);\n"
      "await tools.mcp__srv__ping({});\n"
      "text(ALL_TOOLS.map(t => t.name).join(','));",
      h);
  expect(out.error.empty(), "script runs: " + out.error);
  expect(f.calls.size() == 4, "four calls");
  expect(f.calls.size() == 4 && has(f.calls[0], "apply_patch") && has(f.calls[0], "*** Begin Patch"), "a string fills patch");
  expect(f.calls.size() == 4 && f.calls[1] == "bash {\"command\":\"false\"}", "a string fills command");
  expect(f.calls.size() == 4 && has(f.calls[2], "bash") && has(f.calls[2], "wait_ms"), "exec_command is bash, objects pass through");
  expect(has(out.output, "failed with 1 boom"), "text joins values: " + out.output);
  expect(has(out.output, "\"output\":\"ran bash\""), "objects print as JSON");
  expect(has(out.output, "bash,apply_patch,search,mcp__srv__ping"), "ALL_TOOLS lists tools");
}

void store_and_load() {
  Fake f;
  ScriptHost h = f.host();
  expect(run_script("store('helper', {n: 2, cmd: 'npm test'});", h).error.empty(), "store");
  ScriptOutcome out = run_script("const v = load('helper'); text(v.n * 21, v.cmd, load('missing'));", h);
  expect(out.output == "42 npm test undefined", "load in a later script: " + out.output);
  out = run_script("store('fn', '(x) => x + 1'); text(eval(load('fn'))(41));", h);
  expect(out.output == "42", "a stored helper can be evaluated: " + out.output);
}

void errors() {
  Fake f;
  ScriptHost h = f.host();
  ScriptOutcome out = run_script("text('before'); throw new Error('bad thing');", h);
  expect(has(out.error, "bad thing") && out.output == "before", "a throw is the error, output kept");
  out = run_script("this is not js", h);
  expect(has(out.error, "SyntaxError"), "syntax errors: " + out.error);
  out = run_script("await tools.mcp__srv__ping('x');", h);
  expect(has(out.error, "takes an object"), "a string for a tool without a main parameter: " + out.error);
  out = run_script("await new Promise(() => {});", h);
  expect(has(out.error, "nothing will settle"), "a promise that never settles");
  out = run_script("text('a'); exit(); text('b');", h);
  expect(out.error.empty() && out.output == "a", "exit() ends early without an error");
  out = run_script("try { exit(); } catch (e) { text('caught'); }", h);
  expect(out.output.empty(), "exit() can't be caught");
  out = run_script("typeof require + typeof fetch + typeof process", h);
  expect(out.error.empty(), "no node globals is not an error");
  out = run_script("text(typeof require, typeof fetch, typeof process, typeof std, typeof os);", h);
  expect(out.output == "undefined undefined undefined undefined undefined", "no way out of the sandbox: " + out.output);
}

void limits_and_aborts() {
  Fake f;
  ScriptHost h = f.host();
  ScriptLimits quick;
  quick.cpu_ms = 200;
  ScriptOutcome out = run_script("for (;;) {}", h, quick);
  expect(has(out.error, "endless loop"), "a runaway loop stops: " + out.error);

  ScriptLimits small;
  small.output_chars = 10;
  out = run_script("text('x'.repeat(100)); text('second');", h, small);
  expect(has(out.output, "Output stopped") && !has(out.output, "second"), "output is capped: " + out.output + out.error);

  out = run_script("let s = ''; await new Promise(r => setTimeout(() => { s = 'timer'; r(); }, 20)); text(s);", h);
  expect(out.output == "timer", "timers: " + out.output + out.error);

  f.abort_on = "bash";
  out = run_script("try { await tools.bash('ls'); } catch (e) {} text('after');", h);
  expect(has(out.error, "denied") && !has(out.output, "after"), "a declined call ends the script, uncatchably");

  f.abort_on.clear();
  f.cancel = true;
  out = run_script("for (;;) {}", h);
  expect(has(out.error, "interrupted"), "an interruption stops a loop: " + out.error);
}

}  // namespace

int main() {
  if (!script_engine_available()) {
    std::printf("script tests skipped: built without the engine\n");
    return 0;
  }
  calls_in_order();
  store_and_load();
  errors();
  limits_and_aborts();
  if (failures) {
    std::fprintf(stderr, "%d script test(s) failed\n", failures);
    return 1;
  }
  std::printf("script tests passed\n");
  return 0;
}
