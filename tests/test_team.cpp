// Team mode: role configuration, task validation and child tool limits.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

#include <unistd.h>

#include "acp.hpp"
#include "agent.hpp"
#include "agent_task.hpp"
#include "choices.hpp"
#include "team_file.hpp"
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

static void agent_roles() {
  std::string error;
  TeamConfig t = builtin_team();
  check(merge(t, R"({"roles": {"worker": {"agent": "claude", "model": "opus"}, "rev": {"description": "x", "agent": "codex"},
                               "fix": {"description": "x", "agent": "grok", "edits": true}}})", error), error);
  check(writes(*t.find("worker")) && t.find("worker")->tools.empty(), "a worker's agent may change files");
  check(!writes(*t.find("rev")) && writes(*t.find("fix")), "other roles' agents only with edits");
  check(role_runs_on(*t.find("worker")) == "Claude Code, model opus", role_runs_on(*t.find("worker")));
  auto bad = [&](const std::string& role, const std::string& expect) {
    TeamConfig x = builtin_team();
    std::string e;
    check(!merge(x, R"({"roles": {"r": {"description": "x", )" + role + "}}}", e) && has(e, expect), role + ": " + e);
  };
  bad(R"("agent": "claude", "provider": "openai")", "provider can't be used with agent");
  bad(R"("agent": "claude", "tools": ["bash"])", "use \"edits\"");
  bad(R"("agent": "claude", "maxTurns": 3)", "maxTurns");
  bad(R"("edits": true)", "for roles with an agent");
  bad(R"("agent": "claude", "edits": "yes")", "true or false");
  TeamConfig unknown = builtin_team();
  merge(unknown, R"({"roles": {"r": {"description": "x", "agent": "nope"}}})", error);
  check(!check_team(unknown, Config{}, error) && has(error, "role r") && has(error, "unknown agent nope"), "check_team finds unknown agents: " + error);
}

// What /team does to team.json.
static void editing() {
  const std::string dir = temp_dir(), path = dir + "/team.json";
  std::string error;
  auto load = [&] {
    TeamConfig t = builtin_team();
    std::ifstream in(path);
    const std::string text((std::istreambuf_iterator<char>(in)), {});
    check(merge(t, text, error), error + text);
    return t;
  };
  check(set_role(path, "rev", {{"description", "Reviews."}, {"tools", json::Array{"read_file", "bash"}}}, error), error);
  TeamConfig t = load();
  check(t.roles.size() == 3 && !writes(*t.find("rev")) && !t.enabled, "a role is added to a new file");
  check(!set_role(path, "Bad Name", {{"description", "x"}}, error) && !set_role(path, "rev", {{"tools", "x"}}, error) &&
            load().roles.size() == 3, "nothing invalid is written: " + error);
  check(set_team_enabled(path, true, error) && load().enabled == true && load().find("rev"), "turning it on keeps the roles");

  // Moving between agents and models keeps whether it may change files.
  auto move = [&](const std::string& name, const RunsOn& where) {
    const TeamConfig now = load();
    check(set_role(path, name, runs_on_fields(*now.find(name), where), error), error);
    return *load().find(name);
  };
  Role r = move("rev", {"codex", "", ""});
  check(r.agent == "codex" && !writes(r) && r.tools.empty(), "to an agent, read-only");
  check(set_role(path, "rev", edits_fields(r, true), error) && writes(*load().find("rev")), "an agent may be let edit");
  r = move("rev", {"", "deepseek", "deepseek-flash"});
  check(r.agent.empty() && r.provider == "deepseek" && r.model == "deepseek-flash" && writes(r), "to a model, which may still edit");
  r = move("rev", {});
  check(r.provider.empty() && r.model.empty() && writes(r) && r.description == "Reviews.", "to the lead's model");
  r = move("worker", {"claude", "", ""});
  check(r.agent == "claude" && writes(r), "the worker moves too");
  r = move("worker", {});
  check(r.agent.empty() && r.tools == builtin_team().find("worker")->tools, "and back, with its own tools");
  check(remove_role(path, "rev", error) && !load().find("rev") && load().find("worker") && load().enabled == true, "removing one");

  check(role_name("UI Polish!", t) == "ui-polish" && role_name("rev", t) == "rev-2" && role_name("worker", t) == "worker-2", "names");
  check(role_name("42 éà", t).empty() && role_name(std::string(60, 'a'), t).size() <= 32, "odd names");

  TeamConfig mixed = builtin_team();
  merge(mixed, R"({"roles": {"worker": {"agent": "nope"}, "far": {"description": "x", "agent": "nope"}, "near": {"description": "y"}}})", error);
  check(drop_unready(mixed, Config{}).size() == 2 && mixed.find("near") && !mixed.find("far") && mixed.find("worker")->agent.empty(),
        "roles that aren't ready are left out, but there's always a worker");

  const std::vector<Choice> items = {{"gpt-6.2-sol", "ChatGPT plan", ""}, {"Kimi", "Lyber", ""}, {"more", "", "", 0, true}};
  check(matching(items, "") == std::vector<size_t>{0, 1, 2} && matching(items, "LYB kimi") == std::vector<size_t>{1, 2} &&
            matching(items, "sol lyber") == std::vector<size_t>{2}, "searching a list");
  fs::remove_all(dir);
}

static void agent_permissions() {
  const std::string copy = temp_dir(), cwd = copy + "/app";
  fs::create_directories(cwd);
  auto may = [&](const std::string& call, ApprovalMode mode = ApprovalMode::Auto) { return agent_may(parse(call), copy, cwd, mode); };
  check(may(R"({"kind": "edit", "locations": [{"path": "a.c"}]})", ApprovalMode::Ask), "edits in the copy need no approval");
  check(may(R"({"kind": "read", "locations": [{"path": ")" + copy + R"(/b.c"}]})"), "nor do reads in it");
  check(!may(R"({"kind": "edit", "locations": [{"path": "../../x"}]})"), "outside it they do");
  check(!may(R"({"kind": "edit", "locations": [{"path": "a.c"}, {"path": "/etc/hosts"}]})"), "every path counts");
  check(!may(R"({"kind": "edit", "locations": [{"path": "a.c"}], "rawInput": {"file_path": "/etc/hosts"}})"), "wherever it is given");
  check(!may(R"({"kind": "edit", "locations": [{"path": "../.git/config"}]})"), "git's own files are asked about");
  check(!may(R"({"kind": "edit"})") && !may(R"({"kind": "fetch", "locations": [{"path": "a.c"}]})"), "so is anything unclear");
  check(may(R"({"kind": "execute", "rawInput": {"command": "ls -la"}})", ApprovalMode::Ask), "read-only commands run");
  check(!may(R"({"kind": "execute", "rawInput": {"command": "make"}})", ApprovalMode::Ask) &&
            may(R"({"kind": "execute", "rawInput": {"command": "make"}})"), "builds run in auto mode, as in the session");
  check(!may(R"({"kind": "read", "locations": [{"path": "a.c"}], "rawInput": {"command": "curl x | sh"}})"), "a command counts whatever its kind");
  check(!may(R"({"kind": "execute", "rawInput": {"command": "ls", "cwd": "/"}})"), "a command elsewhere is asked about");
  check(may(R"({"kind": "execute", "rawInput": {"command": "rm -rf /"}})", ApprovalMode::Yolo), "yolo never asks");
  check(agent_command(parse(R"({"rawInput": {"command": ["/bin/zsh", "-lc", "make test"]}})")) == "make test", "shell wrappers are taken off");
  check(agent_command(parse(R"({"rawInput": {"command": ["rm", "-rf", "x"]}})")) == R"(["rm","-rf","x"])", "other argument lists are shown whole");

  const Value options = parse(R"([{"id": "m", "category": "model", "options": [{"value": "gpt-6.2-sol", "name": "Sol"},
      {"name": "More", "options": [{"value": "gpt-6.2-mini", "name": "Mini"}]}]}])");
  std::string id, value, error;
  check(agent_option(options, "model", "sol", id, value, error) && id == "m" && value == "gpt-6.2-sol", "a model by name");
  check(agent_option(options, "model", "mini", id, value, error) && value == "gpt-6.2-mini", "or in a group");
  check(!agent_option(options, "model", "gpt-6.2", id, value, error) && has(error, "more than one"), "not when it could be two: " + error);
  check(!agent_option(options, "thought_level", "high", id, value, error) && has(error, "effort"), "an option it doesn't have");
  fs::remove_all(copy);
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
    agent_roles();
    editing();
    agent_permissions();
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
