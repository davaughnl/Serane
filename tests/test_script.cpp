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

// A host with a few pretend tools. It records each call as "tool input-json".
struct Session {
  std::vector<std::string> calls;
  json::Object store;
  bool cancel = false;
  std::string abort_on;  // a tool whose call ends the script
  ScriptHost host;

  Session() {
    host.tools = {{"bash", "Run a command", "command"}, {"apply_patch", "Patch files", "patch"}, {"search", "Search", "query"},
                  {"mcp__srv__ping", "Ping", ""}};
    host.aliases = {{"exec_command", "bash"}};
    host.store = &store;
    host.cancelled = [this] { return cancel; };
    host.call = [this](const std::string& tool, const json::Value& input, std::string& abort) {
      return answer(tool, input, abort);
    };
  }

  // Every command succeeds but `false`.
  json::Value answer(const std::string& tool, const json::Value& input, std::string& abort) {
    calls.push_back(tool + " " + input.dump());
    if (tool == abort_on) abort = "The user denied this tool call.";
    const bool fail = input["command"].as_str() == "false";
    return json::Value(json::Object{{"output", fail ? "boom" : "ran " + tool}, {"ok", !fail}, {"exit_code", fail ? 1 : 0}});
  }

  ScriptOutcome run(const std::string& code, const ScriptLimits& limits = {}) { return run_script(code, host, limits); }
};

void calls_in_order() {
  Session s;
  const ScriptOutcome out = s.run(
      "await tools.apply_patch('*** Begin Patch\\n*** End Patch');\n"
      "const r = await tools.bash('false');\n"
      "if (!r.ok) text('failed with', r.exit_code, r.output);\n"
      "const s = await tools.exec_command({command: 'ls', wait_ms: 5});\n"
      "text(s);\n"
      "await tools.mcp__srv__ping({});\n"
      "text(ALL_TOOLS.map(t => t.name).join(','));");
  expect(out.error.empty(), "script runs: " + out.error);
  expect(s.calls.size() == 4, "four calls");
  if (s.calls.size() == 4) {
    expect(has(s.calls[0], "apply_patch") && has(s.calls[0], "*** Begin Patch"), "a string fills patch");
    expect(s.calls[1] == "bash {\"command\":\"false\"}", "a string fills command");
    expect(has(s.calls[2], "bash") && has(s.calls[2], "wait_ms"), "exec_command is bash, objects pass through");
  }
  expect(has(out.output, "failed with 1 boom"), "text joins values: " + out.output);
  expect(has(out.output, "\"output\":\"ran bash\""), "objects print as JSON");
  expect(has(out.output, "bash,apply_patch,search,mcp__srv__ping"), "ALL_TOOLS lists tools");
}

void store_and_load() {
  Session s;
  expect(s.run("store('helper', {n: 2, cmd: 'npm test'});").error.empty(), "store");
  const ScriptOutcome loaded = s.run("const v = load('helper'); text(v.n * 21, v.cmd, load('missing'));");
  expect(loaded.output == "42 npm test undefined", "load in a later script: " + loaded.output);
  const ScriptOutcome evaluated = s.run("store('fn', '(x) => x + 1'); text(eval(load('fn'))(41));");
  expect(evaluated.output == "42", "a stored helper can be evaluated: " + evaluated.output);
}

void errors() {
  Session s;
  const ScriptOutcome thrown = s.run("text('before'); throw new Error('bad thing');");
  expect(has(thrown.error, "bad thing") && thrown.output == "before", "a throw is the error, output kept");

  struct Failure {
    const char *code, *error, *what;
  };
  for (const Failure& f : {Failure{"this is not js", "SyntaxError", "syntax errors: "},
                           Failure{"await tools.mcp__srv__ping('x');", "takes an object",
                                   "a string for a tool without a main parameter: "},
                           Failure{"await new Promise(() => {});", "nothing will settle", "a promise that never settles: "}}) {
    const ScriptOutcome out = s.run(f.code);
    expect(has(out.error, f.error), f.what + out.error);
  }
}

void exiting() {
  Session s;
  const ScriptOutcome early = s.run("text('a'); exit(); text('b');");
  expect(early.error.empty() && early.output == "a", "exit() ends early without an error");
  expect(s.run("try { exit(); } catch (e) { text('caught'); }").output.empty(), "exit() can't be caught");
}

void sandbox() {
  Session s;
  expect(s.run("typeof require + typeof fetch + typeof process").error.empty(), "no node globals is not an error");
  const ScriptOutcome out = s.run("text(typeof require, typeof fetch, typeof process, typeof std, typeof os);");
  expect(out.output == "undefined undefined undefined undefined undefined", "no way out of the sandbox: " + out.output);
}

void limits() {
  Session s;
  ScriptLimits quick;
  quick.cpu_ms = 200;
  const ScriptOutcome runaway = s.run("for (;;) {}", quick);
  expect(has(runaway.error, "endless loop"), "a runaway loop stops: " + runaway.error);

  ScriptLimits small;
  small.output_chars = 10;
  const ScriptOutcome capped = s.run("text('x'.repeat(100)); text('second');", small);
  expect(has(capped.output, "Output stopped") && !has(capped.output, "second"), "output is capped: " + capped.output + capped.error);

  const ScriptOutcome timer = s.run("let s = ''; await new Promise(r => setTimeout(() => { s = 'timer'; r(); }, 20)); text(s);");
  expect(timer.output == "timer", "timers: " + timer.output + timer.error);
}

void aborts() {
  Session s;
  s.abort_on = "bash";
  const ScriptOutcome declined = s.run("try { await tools.bash('ls'); } catch (e) {} text('after');");
  expect(has(declined.error, "denied") && !has(declined.output, "after"), "a declined call ends the script, uncatchably");

  s.abort_on.clear();
  s.cancel = true;
  const ScriptOutcome stopped = s.run("for (;;) {}");
  expect(has(stopped.error, "interrupted"), "an interruption stops a loop: " + stopped.error);
}

}  // namespace

int main() {
  if (!script_engine_available()) {
    std::printf("script tests skipped: built without the engine\n");
    return 0;
  }
  for (void (*test)() : {calls_in_order, store_and_load, errors, exiting, sandbox, limits, aborts}) test();
  if (failures) {
    std::fprintf(stderr, "%d script test(s) failed\n", failures);
    return 1;
  }
  std::printf("script tests passed\n");
  return 0;
}
