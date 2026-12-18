// Team mode: role configuration, task validation and child tool limits.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

#include <unistd.h>

#include "agent.hpp"
#include "provider.hpp"
#include "roles.hpp"
#include "task_group.hpp"

using namespace ax;
using json::Value;
namespace fs = std::filesystem;

static void check(bool ok, const std::string& message) { if (!ok) throw std::runtime_error(message); }
static bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

static Value parse(const std::string& text) { return json::parse(text); }

static bool merge(TeamConfig& team, const std::string& text, std::string& error, const std::string& dir = "/nonexistent") {
  return merge_team_file(team, parse(text), "team.json", dir, error);
}

static std::string temp_dir() {
  std::string tmpl = (fs::temp_directory_path() / "pikachu-team-XXXXXX").string();
  check(mkdtemp(tmpl.data()) != nullptr, "mkdtemp");
  return fs::weakly_canonical(tmpl).string();
}

static void cancelled_before_start() {
  struct TestFrontend : Frontend {
    Approval approve(const std::string&, const std::string&, const Value&, const std::string&, std::string&) override {
      return Approval::Deny;
    }
    TurnStats last;
    void turn_end(const TurnStats& stats) override { last = stats; }
  } frontend;
  std::atomic<bool> cancelled{true};
  Config config;
  config.base_url = "http://127.0.0.1:1";
  Agent child(config, &frontend, nullptr, &cancelled);
  check(child.run_turn(std::string("cancelled")) == "cancelled", "preserve cancellation before worker start");
  check(cancelled && frontend.last.stop_reason == "cancelled" && frontend.last.requests == 0,
        "cancelled child must not contact the provider");
}

static void builtins() {
  const TeamConfig t = builtin_team();
  check(t.roles.size() == 2 && t.roles[0].name == "orchestrator" && t.roles[1].name == "worker", "two built-in roles");
  check(writes(t.roles[1]) && !writes(t.roles[0]), "the worker writes, the orchestrator has no child tools");
  check(!t.enabled.has_value() && t.max_parallel == 4, "off unless something says otherwise");
}

static void team_files() {
  std::string error;
  TeamConfig t = builtin_team();
  check(merge(t, R"({"enabled": true, "maxParallel": 2, "roles": {
      "orchestrator": {"provider": "anthropic", "model": "claude-fable-5-2"},
      "worker": {"provider": "deepseek", "model": "deepseek-flash", "effort": "low"},
      "reviewer": {"description": "Reviews changes.", "tools": ["read_file", "bash"], "instructions": "Be strict.", "maxTurns": 9}}})",
              error), "a valid file: " + error);
  check(t.enabled == true && t.max_parallel == 2, "enabled and maxParallel are read");
  check(t.roles.size() == 3 && t.roles[2].name == "reviewer", "custom roles come after the built-in ones");
  const Role* w = t.find("worker");
  check(w && w->provider == "deepseek" && w->effort == "low" && writes(*w), "worker keeps its default tools when overridden");
  check(!w->description.empty(), "and its description");
  const Role* r = t.find("reviewer");
  check(r && r->tools.size() == 2 && r->instructions == "Be strict." && r->max_turns == 9 && r->source == "team.json", "custom role");

  TeamConfig custom = builtin_team();
  check(merge(custom, R"({"roles": {"helper": {"description": "Looks things up."}}})", error), "minimal custom role");
  check(custom.find("helper")->tools == std::vector<std::string>{"read_file"}, "custom roles default to read_file only");

  auto bad = [&](const std::string& text, const std::string& expect) {
    TeamConfig x = builtin_team();
    std::string e;
    check(!merge(x, text, e), "should be refused: " + text);
    check(has(e, expect), "error for " + text + " mentions " + expect + ": " + e);
  };
  bad(R"({"teams": {}})", "unknown field teams");
  bad(R"({"enabled": "yes"})", "enabled must be true or false");
  bad(R"({"maxParallel": 9})", "maxParallel");
  bad(R"({"maxParallel": 0})", "maxParallel");
  bad(R"({"roles": {"orchestrator": {"tools": ["bash"]}}})", "only takes provider, model and effort");
  bad(R"({"roles": {"helper": {"provider": "openai"}}})", "needs a description");
  bad(R"({"roles": {"helper": {"description": "x", "tools": ["process"]}}})", "isn't one of");
  bad(R"({"roles": {"helper": {"description": "x", "tools": ["bash", "bash"]}}})", "twice");
  bad(R"({"roles": {"Helper": {"description": "x"}}})", "role name");
  bad(R"({"roles": {"helper": {"description": "x", "colour": "red"}}})", "unknown field colour");
  bad(R"({"roles": {"helper": {"description": "x", "maxTurns": 1.5}}})", "maxTurns");
  bad(R"({"roles": {"helper": {"description": "x", "model": ""}}})", "single-line");
  bad(R"({"roles": {"helper": {"description": "x", "instructions": "a", "instructionsFile": "b.md"}}})", "not both");
}

static void instruction_files() {
  const std::string dir = temp_dir();
  fs::create_directories(dir + "/roles");
  std::ofstream(dir + "/roles/rev.md") << "Check the edge cases.";
  std::ofstream(fs::path(dir).parent_path() / "outside-pikachu-team.md") << "nope";
  std::string error;
  TeamConfig t = builtin_team();
  check(merge(t, R"({"roles": {"rev": {"description": "x", "instructionsFile": "roles/rev.md"}}})", error, dir), error);
  check(t.find("rev")->instructions == "Check the edge cases.", "instructionsFile is read relative to team.json");
  check(!merge(t, R"({"roles": {"rev": {"description": "x", "instructionsFile": "../outside-pikachu-team.md"}}})", error, dir) &&
            has(error, "inside"), "instructionsFile can't leave its folder");
  check(!merge(t, R"({"roles": {"rev": {"description": "x", "instructionsFile": "missing.md"}}})", error, dir) &&
            has(error, "can't read"), "a missing instructionsFile is an error");
  fs::remove(fs::path(dir).parent_path() / "outside-pikachu-team.md");
  fs::remove_all(dir);
}

static void loading() {
  const std::string home = temp_dir(), project = temp_dir();
  setenv("PIKACHU_TEAM_FILE", (home + "/team.json").c_str(), 1);
  std::ofstream(home + "/team.json") << R"({"roles": {"rev": {"description": "user's", "model": "a"}, "doc": {"description": "docs"}}})";
  fs::create_directories(project + "/.pikachu");
  std::ofstream(project + "/.pikachu/team.json") << R"({"enabled": true, "roles": {"rev": {"description": "project's"}}})";
  TeamConfig t;
  std::string skipped, error;
  check(load_team(project, false, t, skipped, error), error);
  check(skipped == project + "/.pikachu/team.json" && !t.enabled && t.find("rev")->model == "a", "untrusted project file is skipped");
  check(load_team(project, true, t, skipped, error), error);
  check(t.enabled == true && t.find("rev")->description == "project's" && t.find("rev")->model.empty(),
        "a project role replaces the user's as a whole");
  check(t.find("doc") && t.files.size() == 2, "other user roles stay");
  std::ofstream(project + "/.pikachu/team.json") << "{not json";
  check(!load_team(project, true, t, skipped, error) && has(error, project + "/.pikachu/team.json"), "parse errors name the file");
  unsetenv("PIKACHU_TEAM_FILE");
  fs::remove_all(home);
  fs::remove_all(project);
}

static void switch_precedence() {
  TeamConfig t = builtin_team();
  bool on = true;
  std::string error;
  unsetenv("PIKACHU_TEAM");
  check(team_enabled(std::nullopt, t, on, error) && !on, "off by default");
  t.enabled = true;
  check(team_enabled(std::nullopt, t, on, error) && on, "a file can turn it on");
  setenv("PIKACHU_TEAM", "off", 1);
  check(team_enabled(std::nullopt, t, on, error) && !on, "PIKACHU_TEAM beats the files");
  check(team_enabled(true, t, on, error) && on, "the flag beats PIKACHU_TEAM");
  setenv("PIKACHU_TEAM", "maybe", 1);
  check(!team_enabled(std::nullopt, t, on, error) && has(error, "PIKACHU_TEAM"), "PIKACHU_TEAM must be on or off");
  unsetenv("PIKACHU_TEAM");

  TeamConfig o = builtin_team();
  std::string error2;
  merge(o, R"({"roles": {"orchestrator": {"provider": "openai", "model": "big", "effort": "max"}}})", error2);
  std::string provider, model, effort = "high";
  orchestrator_choice(o, provider, model, effort, false);
  check(provider == "openai" && model == "big" && effort == "max", "the orchestrator role picks the main model");
  provider = "anthropic", model = "", effort = "low";
  orchestrator_choice(o, provider, model, effort, true);
  check(provider == "anthropic" && model.empty() && effort == "low", "-p and -e win over the role");
}

static void child_configs() {
  setenv("ANTHROPIC_API_KEY", "test-key", 1);
  setenv("OPENAI_API_KEY", "test-key", 1);
  unsetenv("PIKACHU_MODEL");
  Config base;
  std::string error;
  check(set_provider(base, "anthropic", "claude-opus-5-5", error), error);
  base.feedback = base.save = base.undo = true;
  TeamConfig t = builtin_team();
  check(merge(t, R"({"roles": {"cheap": {"description": "x", "provider": "openai"},
                               "tuned": {"description": "x", "model": "claude-haiku-5-5", "effort": "low", "maxTurns": 5}}})", error), error);
  Config c;
  check(child_config(base, *t.find("worker"), "", "", "", c, error), error);
  check(c.provider == "anthropic" && c.model == "claude-opus-5-5" && c.effort == base.effort, "worker inherits the orchestrator");
  check(!c.feedback && !c.save && !c.undo && !c.wakes && !c.team && c.role == "worker" && c.max_turns == kDefaultChildTurns,
        "children don't save, undo, watch, wake or delegate");
  check(child_config(base, *t.find("cheap"), "", "", "", c, error), error);
  check(c.provider == "openai" && c.model == find_provider("openai")->models[0].id, "a role's provider brings its default model");
  check(child_config(base, *t.find("tuned"), "", "", "", c, error), error);
  check(c.provider == "anthropic" && c.model == "claude-haiku-5-5" && c.effort == "low" && c.max_turns == 5, "model, effort, turns");
  check(child_config(base, *t.find("tuned"), "", "claude-sonnet-5-5", "medium", c, error), error);
  check(c.model == "claude-sonnet-5-5" && c.effort == "medium", "a task can override model and effort");
  check(!child_config(base, *t.find("worker"), "nope", "", "", c, error) && has(error, "unknown provider"), "unknown provider");
  check(check_team(t, base, error), "check_team accepts working roles: " + error);
  TeamConfig broken = builtin_team();
  merge(broken, R"({"roles": {"x": {"description": "x", "provider": "nope"}}})", error);
  check(!check_team(broken, base, error) && has(error, "role x"), "check_team names the broken role");
}

static void task_requests() {
  const std::string cwd = temp_dir();
  fs::create_directories(cwd + "/src");
  TeamConfig t = builtin_team();
  std::string error;
  merge(t, R"({"roles": {"reviewer": {"description": "Reviews.", "tools": ["read_file"]}}})", error);
  TaskRequest r;
  check(parse_task_request(parse(R"J({"action": "run", "title": "calc", "contract": "add(a,b)", "tasks": [
      {"id": "engine", "role": "worker", "prompt": "engine", "files": ["src/engine.cpp", "src/engine.hpp"]},
      {"id": "ui", "role": "worker", "prompt": "ui", "files": ["web/"]},
      {"id": "look", "role": "reviewer", "prompt": "look"}]})J"), t, cwd, r, error), error);
  check(r.tasks.size() == 3 && r.tasks[0].files[0] == cwd + "/src/engine.cpp" && r.tasks[1].files[0] == cwd + "/web",
        "paths become absolute");
  check(r.title == "calc" && r.contract == "add(a,b)", "title and contract");

  auto bad = [&](const std::string& tasks, const std::string& expect, const std::string& action = "run") {
    TaskRequest x;
    std::string e;
    check(!parse_task_request(parse(R"({"action": ")" + action + R"(", "tasks": )" + tasks + "}"), t, cwd, x, e),
          "should be refused: " + tasks);
    check(has(e, expect), "error for " + tasks + " mentions " + expect + ": " + e);
  };
  bad(R"([{"id": "a", "role": "worker", "prompt": "p"}])", "isn't available yet", "start");
  bad(R"([])", "1 to 8");
  bad(R"([{"id": "a", "role": "orchestrator", "prompt": "p"}])", "orchestrator role is yours");
  bad(R"([{"id": "a", "role": "boss", "prompt": "p"}])", "there is no role boss");
  bad(R"([{"id": "a", "role": "worker"}])", "\"prompt\" is required");
  bad(R"([{"id": "a b", "role": "worker", "prompt": "p"}])", "may only have");
  bad(R"([{"id": "a", "role": "worker", "prompt": "p"}, {"id": "a", "role": "worker", "prompt": "q"}])", "two tasks are called a");
  bad(R"([{"id": "a", "role": "reviewer", "prompt": "p", "files": ["x"]}])", "can't change files");
  bad(R"([{"id": "a", "role": "worker", "prompt": "p", "files": ["../x"]}])", "isn't inside");
  bad(R"([{"id": "a", "role": "worker", "prompt": "p", "files": ["/etc/hosts"]}])", "isn't inside");
  bad(R"([{"id": "a", "role": "worker", "prompt": "p", "files": ["."]}])", "isn't inside");
  bad(R"([{"id": "a", "role": "worker", "prompt": "p", "files": ["src/x.c"]}, {"id": "b", "role": "worker", "prompt": "q", "files": ["src/./x.c"]}])",
      "would both change");
  bad(R"([{"id": "a", "role": "worker", "prompt": "p", "files": ["src"]}, {"id": "b", "role": "worker", "prompt": "q", "files": ["src/x.c"]}])",
      "would both change");
  check(parse_task_request(parse(R"({"action": "run", "tasks": [{"id": "a", "role": "worker", "prompt": "p", "files": ["src/ab.c"]},
      {"id": "b", "role": "worker", "prompt": "q", "files": ["src/a"]}]})"), t, cwd, r, error), "src/a and src/ab.c don't overlap");
  fs::create_directories(cwd + "/link-target");
  fs::create_symlink("/tmp", cwd + "/out");
  bad(R"([{"id": "a", "role": "worker", "prompt": "p", "files": ["out/x"]}])", "isn't inside");

  const std::string brief = task_brief(r, r.tasks[0], *t.find("worker"));
  check(has(brief, "src/ab.c") && has(brief, "only these") && has(brief, "may only read"), "brief lists the files and limits");
  check(!has(task_brief(r, r.tasks[0], *t.find("reviewer")), "Instructions for your role"), "no empty role instructions");
  fs::remove_all(cwd);
}

static void tool_definition() {
  TeamConfig t = builtin_team();
  std::string error;
  merge(t, R"({"roles": {"reviewer": {"description": "Finds bugs."}}})", error);
  const Value def = task_tool_definition(t);
  const std::string text = def["description"].as_str();
  check(def["name"].as_str() == "task" && has(text, "- worker:") && has(text, "- reviewer: Finds bugs.") && !has(text, "- orchestrator"),
        "the definition lists child roles: " + text);
}

static void policies() {
  const std::string cwd = temp_dir();
  ToolPolicy p;
  p.task = "engine";
  p.tools = {"read_file", "edit_file", "bash"};
  p.files = {cwd + "/src", cwd + "/main.c"};
  auto in = [](const std::string& text) { return parse(text); };
  check(p.refuse("read_file", in(R"({"path": "x"})"), cwd).empty(), "reads are fine");
  check(has(p.refuse("write_file", in(R"({"path": "src/a.c"})"), cwd), "can't use write_file"), "tools outside the role");
  check(has(p.refuse("process", in("{}"), cwd), "can't use process"), "no process tool");
  check(p.refuse("edit_file", in(R"({"path": "src/deep/a.c"})"), cwd).empty(), "a folder covers what is in it");
  check(p.refuse("edit_file", in(R"({"path": ")" + cwd + R"(/main.c"})"), cwd).empty(), "absolute paths in scope");
  check(has(p.refuse("edit_file", in(R"({"path": "other.c"})"), cwd), "only change the files"), "outside the scope");
  check(has(p.refuse("edit_file", in(R"({"path": "src/../other.c"})"), cwd), "only change the files"), "no escaping with ..");
  check(has(p.refuse("edit_file", in(R"({"path": "srcx/a.c"})"), cwd), "only change the files"), "prefix isn't a folder");
  check(p.refuse("bash", in(R"({"command": "ls src && grep -n x main.c"})"), cwd).empty(), "read-only commands run");
  check(has(p.refuse("bash", in(R"({"command": "make"})"), cwd), "may only read"), "builds are refused");
  check(has(p.refuse("bash", in(R"({"command": "echo x > other.c"})"), cwd), "may only read"), "redirects are refused");
  fs::remove_all(cwd);
}

int main() {
  try {
    cancelled_before_start();
    builtins();
    team_files();
    instruction_files();
    loading();
    switch_precedence();
    child_configs();
    task_requests();
    tool_definition();
    policies();
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
  }
  std::cout << "team tests passed\n";
  return 0;
}
