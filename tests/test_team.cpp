// Team mode: role configuration, task validation and child tool limits.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

#include "acp.hpp"
#include "agent.hpp"
#include "agent_task.hpp"
#include "choices.hpp"
#include "provider.hpp"
#include "roles.hpp"
#include "task_group.hpp"
#include "team_file.hpp"

using namespace ax;
using json::Value;
namespace fs = std::filesystem;

namespace {

void check(bool ok, const std::string& message) { if (!ok) throw std::runtime_error(message); }
bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

// A folder of its own for one test, removed when the test ends.
struct TempDir {
  std::string path;
  TempDir() {
    std::string tmpl = (fs::temp_directory_path() / "serane-team-XXXXXX").string();
    check(mkdtemp(tmpl.data()) != nullptr, "mkdtemp");
    path = fs::weakly_canonical(tmpl).string();
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
  std::string operator/(const std::string& name) const { return path + "/" + name; }
};

// The built-in team with one more team.json merged in, and what was said if that was refused.
struct Merged {
  TeamConfig team = builtin_team();
  std::string error;
  bool ok;
  explicit Merged(const std::string& file, const std::string& dir = "/nonexistent")
      : ok(merge_team_file(team, json::parse(file), "team.json", dir, error)) {}
  const Role& at(const std::string& name) const {
    const Role* role = team.find(name);
    check(role != nullptr, "no role " + name + " " + error);
    return *role;
  }
};

Merged valid(const std::string& file, const std::string& dir = "/nonexistent") {
  Merged m(file, dir);
  check(m.ok, "a valid file: " + m.error);
  return m;
}

void refused(const std::string& file, const std::string& why, const std::string& dir = "/nonexistent") {
  const Merged m(file, dir);
  check(!m.ok, "should be refused: " + file);
  check(has(m.error, why), "error for " + file + " mentions " + why + ": " + m.error);
}

std::string roles(const std::string& body) { return R"({"roles": {)" + body + "}}"; }

void builtins() {
  const TeamConfig t = builtin_team();
  check(t.roles.size() == 2 && t.roles[0].name == "orchestrator" && t.roles[1].name == "worker", "two built-in roles");
  check(writes(t.roles[1]) && !writes(t.roles[0]), "the worker writes, the orchestrator has no child tools");
  check(!t.enabled.has_value() && t.max_parallel == 4, "off unless something says otherwise");
}

void team_files() {
  const Merged m = valid(R"({"enabled": true, "maxParallel": 2, "roles": {
      "orchestrator": {"provider": "anthropic", "model": "claude-fable-5-2"},
      "worker": {"provider": "deepseek", "model": "deepseek-flash", "effort": "low"},
      "reviewer": {"description": "Reviews changes.", "tools": ["read_file", "bash"], "instructions": "Be strict.", "maxTurns": 9}}})");
  check(m.team.enabled == true && m.team.max_parallel == 2, "enabled and maxParallel are read");
  check(m.team.roles.size() == 3 && m.team.roles[2].name == "reviewer", "custom roles come after the built-in ones");
  const Role& w = m.at("worker");
  check(w.provider == "deepseek" && w.effort == "low" && writes(w), "worker keeps its default tools when overridden");
  check(!w.description.empty(), "and its description");
  const Role& r = m.at("reviewer");
  check(r.tools.size() == 2 && r.instructions == "Be strict." && r.max_turns == 9 && r.source == "team.json", "custom role");
  check(valid(roles(R"("helper": {"description": "Looks things up."})")).at("helper").tools == std::vector<std::string>{"read_file"},
        "custom roles default to read_file only");

  for (const auto& [file, why] : std::initializer_list<std::pair<const char*, const char*>>{
           {R"({"teams": {}})", "unknown field teams"},
           {R"({"enabled": "yes"})", "enabled must be true or false"},
           {R"({"maxParallel": 9})", "maxParallel"},
           {R"({"maxParallel": 0})", "maxParallel"}})
    refused(file, why);
  refused(roles(R"("orchestrator": {"tools": ["bash"]})"), "only takes provider, model and effort");
  refused(roles(R"("helper": {"provider": "openai"})"), "needs a description");
  refused(roles(R"("Helper": {"description": "x"})"), "role name");
  // Each of these is a described role with one bad setting.
  for (const auto& [setting, why] : std::initializer_list<std::pair<const char*, const char*>>{
           {R"("tools": ["process"])", "isn't one of"},
           {R"("tools": ["bash", "bash"])", "twice"},
           {R"("colour": "red")", "unknown field colour"},
           {R"("maxTurns": 1.5)", "maxTurns"},
           {R"("model": "")", "single-line"},
           {R"("instructions": "a", "instructionsFile": "b.md")", "not both"}})
    refused(roles(std::string(R"("helper": {"description": "x", )") + setting + "}"), why);
}

void agent_roles() {
  const Merged m = valid(roles(R"("worker": {"agent": "claude", "model": "opus"}, "rev": {"description": "x", "agent": "codex"},
                                  "fix": {"description": "x", "agent": "grok", "edits": true})"));
  check(writes(m.at("worker")) && m.at("worker").tools.empty(), "a worker's agent may change files");
  check(!writes(m.at("rev")) && writes(m.at("fix")), "other roles' agents only with edits");
  check(role_runs_on(m.at("worker")) == "Claude Code, model opus", role_runs_on(m.at("worker")));
  for (const auto& [setting, why] : std::initializer_list<std::pair<const char*, const char*>>{
           {R"("agent": "claude", "provider": "openai")", "provider can't be used with agent"},
           {R"("agent": "claude", "tools": ["bash"])", "use \"edits\""},
           {R"("agent": "claude", "maxTurns": 3)", "maxTurns"},
           {R"("edits": true)", "for roles with an agent"},
           {R"("agent": "claude", "edits": "yes")", "true or false"}})
    refused(roles(std::string(R"("r": {"description": "x", )") + setting + "}"), why);
  const Merged unknown(roles(R"("r": {"description": "x", "agent": "nope"})"));
  std::string error;
  check(!check_team(unknown.team, Config{}, error) && has(error, "role r") && has(error, "unknown agent nope"),
        "check_team finds unknown agents: " + error);
}

// What /team does to team.json.
void editing() {
  const TempDir dir;
  const std::string path = dir / "team.json";
  std::string error;
  const auto load = [&] {
    std::ifstream in(path);
    return valid(std::string(std::istreambuf_iterator<char>(in), {})).team;
  };
  const auto role = [&](const std::string& name) {
    const TeamConfig now = load();
    const Role* found = now.find(name);
    check(found != nullptr, "no role " + name);
    return *found;
  };
  check(set_role(path, "rev", {{"description", "Reviews."}, {"tools", json::Array{"read_file", "bash"}}}, error), error);
  const TeamConfig first = load();
  check(first.roles.size() == 3 && !writes(*first.find("rev")) && !first.enabled, "a role is added to a new file");
  check(!set_role(path, "Bad Name", {{"description", "x"}}, error) && !set_role(path, "rev", {{"tools", "x"}}, error) &&
            load().roles.size() == 3, "nothing invalid is written: " + error);
  check(set_team_enabled(path, true, error) && load().enabled == true && load().find("rev"), "turning it on keeps the roles");

  // Moving between agents and models keeps whether it may change files.
  const auto move = [&](const std::string& name, const RunsOn& where) {
    check(set_role(path, name, runs_on_fields(role(name), where), error), error);
    return role(name);
  };
  Role r = move("rev", {"codex", "", ""});
  check(r.agent == "codex" && !writes(r) && r.tools.empty(), "to an agent, read-only");
  check(set_role(path, "rev", edits_fields(r, true), error) && writes(role("rev")), "an agent may be let edit");
  r = move("rev", {"", "deepseek", "deepseek-flash"});
  check(r.agent.empty() && r.provider == "deepseek" && r.model == "deepseek-flash" && writes(r), "to a model, which may still edit");
  r = move("rev", {});
  check(r.provider.empty() && r.model.empty() && writes(r) && r.description == "Reviews.", "to the lead's model");
  r = move("worker", {"claude", "", ""});
  check(r.agent == "claude" && writes(r), "the worker moves too");
  r = move("worker", {});
  check(r.agent.empty() && r.tools == builtin_team().find("worker")->tools, "and back, with its own tools");
  check(remove_role(path, "rev", error) && !load().find("rev") && load().find("worker") && load().enabled == true, "removing one");

  for (const auto& [typed, name] : std::initializer_list<std::pair<const char*, const char*>>{
           {"UI Polish!", "ui-polish"}, {"rev", "rev-2"}, {"worker", "worker-2"}})
    check(role_name(typed, first) == name, std::string("names: ") + typed);
  check(role_name("42 éà", first).empty() && role_name(std::string(60, 'a'), first).size() <= 32, "odd names");

  Merged mixed(roles(R"("worker": {"agent": "nope"}, "far": {"description": "x", "agent": "nope"}, "near": {"description": "y"})"));
  check(drop_unready(mixed.team, Config{}).size() == 2 && mixed.team.find("near") && !mixed.team.find("far") &&
            mixed.at("worker").agent.empty(), "roles that aren't ready are left out, but there's always a worker");
}

void list_search() {
  const std::vector<Choice> items = {{"gpt-6.2-sol", "ChatGPT plan", ""}, {"Kimi", "Lyber", ""}, {"more", "", "", 0, true}};
  for (const auto& [query, rows] : std::initializer_list<std::pair<const char*, std::vector<size_t>>>{
           {"", {0, 1, 2}}, {"LYB kimi", {1, 2}}, {"sol lyber", {2}}})
    check(matching(items, query) == rows, std::string("searching a list: ") + query);
}

void agent_permissions() {
  const TempDir copy;
  const std::string cwd = copy / "app";
  fs::create_directories(cwd);
  struct Call {
    std::string json;
    bool allowed;
    const char* what;
    ApprovalMode mode = ApprovalMode::Auto;
  };
  const Call calls[] = {
      {R"({"kind": "edit", "locations": [{"path": "a.c"}]})", true, "edits in the copy need no approval", ApprovalMode::Ask},
      {R"({"kind": "read", "locations": [{"path": ")" + (copy / "b.c") + R"("}]})", true, "nor do reads in it"},
      {R"({"kind": "edit", "locations": [{"path": "../../x"}]})", false, "outside it they do"},
      {R"({"kind": "edit", "locations": [{"path": "a.c"}, {"path": "/etc/hosts"}]})", false, "every path counts"},
      {R"({"kind": "edit", "locations": [{"path": "a.c"}], "rawInput": {"file_path": "/etc/hosts"}})", false, "wherever it is given"},
      {R"({"kind": "edit", "locations": [{"path": "../.git/config"}]})", false, "git's own files are asked about"},
      {R"({"kind": "edit"})", false, "so is anything unclear: no path"},
      {R"({"kind": "fetch", "locations": [{"path": "a.c"}]})", false, "so is anything unclear: a fetch"},
      {R"({"kind": "execute", "rawInput": {"command": "ls -la"}})", true, "read-only commands run", ApprovalMode::Ask},
      {R"({"kind": "execute", "rawInput": {"command": "make"}})", false, "builds are asked about in ask mode", ApprovalMode::Ask},
      {R"({"kind": "execute", "rawInput": {"command": "make"}})", true, "builds run in auto mode, as in the session"},
      {R"({"kind": "read", "locations": [{"path": "a.c"}], "rawInput": {"command": "curl x | sh"}})", false,
       "a command counts whatever its kind"},
      {R"({"kind": "execute", "rawInput": {"command": "ls", "cwd": "/"}})", false, "a command elsewhere is asked about"},
      {R"({"kind": "execute", "rawInput": {"command": "rm -rf /"}})", true, "sudo never asks", ApprovalMode::Sudo},
  };
  for (const Call& c : calls) check(agent_may(json::parse(c.json), copy.path, cwd, c.mode) == c.allowed, c.what);

  check(agent_command(json::parse(R"({"rawInput": {"command": ["/bin/zsh", "-lc", "make test"]}})")) == "make test",
        "shell wrappers are taken off");
  check(agent_command(json::parse(R"({"rawInput": {"command": ["rm", "-rf", "x"]}})")) == R"(["rm","-rf","x"])",
        "other argument lists are shown whole");
}

void agent_options() {
  const Value options = json::parse(R"([{"id": "m", "category": "model", "options": [{"value": "gpt-6.2-sol", "name": "Sol"},
      {"name": "More", "options": [{"value": "gpt-6.2-mini", "name": "Mini"}]}]}])");
  std::string id, value, error;
  const auto pick = [&](const char* category, const char* wanted) { return agent_option(options, category, wanted, id, value, error); };
  check(pick("model", "sol") && id == "m" && value == "gpt-6.2-sol", "a model by name");
  check(pick("model", "mini") && value == "gpt-6.2-mini", "or in a group");
  check(!pick("model", "gpt-6.2") && has(error, "more than one"), "not when it could be two: " + error);
  check(!pick("thought_level", "high") && has(error, "effort"), "an option it doesn't have");
}

void instruction_files() {
  const TempDir dir;
  fs::create_directories(dir / "roles");
  std::ofstream(dir / "roles/rev.md") << "Check the edge cases.";
  const fs::path outside = fs::path(dir.path).parent_path() / "outside-serane-team.md";
  std::ofstream(outside) << "nope";
  const auto rev = [](const char* file) {
    return roles(std::string(R"("rev": {"description": "x", "instructionsFile": ")") + file + R"("})");
  };
  check(valid(rev("roles/rev.md"), dir.path).at("rev").instructions == "Check the edge cases.",
        "instructionsFile is read relative to team.json");
  refused(rev("../outside-serane-team.md"), "inside", dir.path);
  refused(rev("missing.md"), "can't read", dir.path);
  fs::remove(outside);
}

void loading() {
  const TempDir home, project;
  const std::string user_file = home / "team.json", project_file = project / ".serane/team.json";
  setenv("SERANE_TEAM_FILE", user_file.c_str(), 1);
  std::ofstream(user_file) << roles(R"("rev": {"description": "user's", "model": "a"}, "doc": {"description": "docs"})");
  fs::create_directories(project / ".serane");
  std::ofstream(project_file) << R"({"enabled": true, "roles": {"rev": {"description": "project's"}}})";
  TeamConfig t;
  std::string skipped, error;
  const auto load = [&](bool trusted) { return load_team(project.path, trusted, t, skipped, error); };
  check(load(false), error);
  check(skipped == project_file && !t.enabled && t.find("rev")->model == "a", "untrusted project file is skipped");
  check(load(true), error);
  check(t.enabled == true && t.find("rev")->description == "project's" && t.find("rev")->model.empty(),
        "a project role replaces the user's as a whole");
  check(t.find("doc") && t.files.size() == 2, "other user roles stay");
  std::ofstream(project_file) << "{not json";
  check(!load(true) && has(error, project_file), "parse errors name the file");
  unsetenv("SERANE_TEAM_FILE");
}

void switch_precedence() {
  struct Switch {
    std::optional<bool> files;
    const char* env;  // SERANE_TEAM, or null for unset
    std::optional<bool> flag;
    bool on;
    const char* what;
  };
  for (const Switch& s : std::initializer_list<Switch>{
           {{}, nullptr, {}, false, "off by default"},
           {true, nullptr, {}, true, "a file can turn it on"},
           {true, "off", {}, false, "SERANE_TEAM beats the files"},
           {true, "off", true, true, "the flag beats SERANE_TEAM"}}) {
    TeamConfig t = builtin_team();
    t.enabled = s.files;
    s.env ? setenv("SERANE_TEAM", s.env, 1) : unsetenv("SERANE_TEAM");
    bool on = !s.on;
    std::string error;
    check(team_enabled(s.flag, t, on, error) && on == s.on, s.what);
  }
  setenv("SERANE_TEAM", "maybe", 1);
  bool on = true;
  std::string error;
  check(!team_enabled(std::nullopt, builtin_team(), on, error) && has(error, "SERANE_TEAM"), "SERANE_TEAM must be on or off");
  unsetenv("SERANE_TEAM");

  const TeamConfig o = Merged(roles(R"("orchestrator": {"provider": "openai", "model": "big", "effort": "max"})")).team;
  std::string provider, model, effort = "high";
  orchestrator_choice(o, provider, model, effort, false);
  check(provider == "openai" && model == "big" && effort == "max", "the orchestrator role picks the main model");
  provider = "anthropic", model = "", effort = "low";
  orchestrator_choice(o, provider, model, effort, true);
  check(provider == "anthropic" && model.empty() && effort == "low", "-s and -e win over the role");
}

void child_configs() {
  setenv("ANTHROPIC_API_KEY", "test-key", 1);
  setenv("OPENAI_API_KEY", "test-key", 1);
  unsetenv("SERANE_MODEL");
  Config base, c;
  std::string error;
  check(set_provider(base, "anthropic", "claude-opus-5-5", error), error);
  base.feedback = base.save = base.undo = true;
  const Merged m = valid(roles(R"("cheap": {"description": "x", "provider": "openai"},
                                  "tuned": {"description": "x", "model": "claude-haiku-5-5", "effort": "low", "maxTurns": 5})"));
  const auto child = [&](const char* role, const char* provider = "", const char* model = "", const char* effort = "") {
    return child_config(base, m.at(role), provider, model, effort, c, error);
  };
  check(child("worker"), error);
  check(c.provider == "anthropic" && c.model == "claude-opus-5-5" && c.effort == base.effort, "worker inherits the orchestrator");
  check(!c.feedback && !c.save && !c.undo && !c.wakes && !c.team && c.role == "worker" && c.max_turns == kDefaultChildTurns,
        "children don't save, undo, watch, wake or delegate");
  check(child("cheap"), error);
  check(c.provider == "openai" && c.model == find_provider("openai")->models[0].id, "a role's provider brings its default model");
  check(child("tuned"), error);
  check(c.provider == "anthropic" && c.model == "claude-haiku-5-5" && c.effort == "low" && c.max_turns == 5, "model, effort, turns");
  check(child("tuned", "", "claude-sonnet-5-5", "medium"), error);
  check(c.model == "claude-sonnet-5-5" && c.effort == "medium", "a task can override model and effort");
  check(!child("worker", "nope") && has(error, "unknown provider"), "unknown provider");
  check(check_team(m.team, base, error), "check_team accepts working roles: " + error);
  const Merged broken(roles(R"("x": {"description": "x", "provider": "nope"})"));
  check(!check_team(broken.team, base, error) && has(error, "role x"), "check_team names the broken role");
}

// One task of a `run` call, as JSON. `files` is the inside of the array.
std::string task(const std::string& id, const std::string& role = "worker", const std::string& files = "") {
  return R"({"id": ")" + id + R"(", "role": ")" + role + R"(", "prompt": "p")" +
         (files.empty() ? "" : R"(, "files": [)" + files + "]") + "}";
}

void task_requests() {
  const TempDir dir;
  const std::string& cwd = dir.path;
  fs::create_directories(dir / "src");
  const TeamConfig t = Merged(roles(R"("reviewer": {"description": "Reviews.", "tools": ["read_file"]})")).team;
  std::string error;
  TaskRequest r;
  check(parse_task_request(json::parse(R"J({"action": "run", "title": "calc", "contract": "add(a,b)", "tasks": [
      {"id": "engine", "role": "worker", "prompt": "engine", "files": ["src/engine.cpp", "src/engine.hpp"]},
      {"id": "ui", "role": "worker", "prompt": "ui", "files": ["web/"]},
      {"id": "look", "role": "reviewer", "prompt": "look"}]})J"), t, cwd, r, error), error);
  check(r.tasks.size() == 3 && r.tasks[0].files[0] == dir / "src/engine.cpp" && r.tasks[1].files[0] == dir / "web",
        "paths become absolute");
  check(r.title == "calc" && r.contract == "add(a,b)", "title and contract");

  const auto bad = [&](const std::string& tasks, const std::string& expect, const std::string& action = "run") {
    TaskRequest x;
    std::string e;
    check(!parse_task_request(json::parse(R"({"action": ")" + action + R"(", "tasks": [)" + tasks + "]}"), t, cwd, x, e),
          "should be refused: " + tasks);
    check(has(e, expect), "error for " + tasks + " mentions " + expect + ": " + e);
  };
  bad(task("a"), "isn't available yet", "start");
  bad("", "1 to 8");
  bad(task("a", "orchestrator"), "orchestrator role is yours");
  bad(task("a", "boss"), "there is no role boss");
  bad(R"({"id": "a", "role": "worker"})", "\"prompt\" is required");
  bad(task("a b"), "may only have");
  bad(task("a") + "," + task("a"), "two tasks are called a");
  bad(task("a", "reviewer", R"("x")"), "can't change files");
  for (const char* outside : {R"("../x")", R"("/etc/hosts")", R"(".")"}) bad(task("a", "worker", outside), "isn't inside");
  for (const char* first : {R"("src/x.c")", R"("src")"}) {
    const char* second = std::string(first) == R"("src")" ? R"("src/x.c")" : R"("src/./x.c")";
    bad(task("a", "worker", first) + "," + task("b", "worker", second), "would both change");
  }
  const std::string apart = task("a", "worker", R"("src/ab.c")") + "," + task("b", "worker", R"("src/a")");
  check(parse_task_request(json::parse(R"({"action": "run", "tasks": [)" + apart + "]}"), t, cwd, r, error),
        "src/a and src/ab.c don't overlap");
  fs::create_directories(dir / "link-target");
  fs::create_symlink("/tmp", dir / "out");
  bad(task("a", "worker", R"("out/x")"), "isn't inside");

  const std::string brief = task_brief(r, r.tasks[0], *t.find("worker"));
  check(has(brief, "src/ab.c") && has(brief, "only these") && has(brief, "may only read"), "brief lists the files and limits");
  check(!has(task_brief(r, r.tasks[0], *t.find("reviewer")), "Instructions for your role"), "no empty role instructions");
}

void tool_definition() {
  const Value def = task_tool_definition(Merged(roles(R"("reviewer": {"description": "Finds bugs."})")).team);
  const std::string text = def["description"].as_str();
  check(def["name"].as_str() == "task" && has(text, "- worker:") && has(text, "- reviewer: Finds bugs.") && !has(text, "- orchestrator"),
        "the definition lists child roles: " + text);
}

void policies() {
  const TempDir dir;
  ToolPolicy p;
  p.task = "engine";
  p.tools = {"read_file", "edit_file", "bash"};
  p.files = {dir / "src", dir / "main.c"};
  struct Use {
    const char* tool;
    std::string input;
    const char* refusal;  // part of it, or "" when the call may run
    const char* what;
  };
  const char* kScope = "only change the files";
  const Use uses[] = {
      {"read_file", R"({"path": "x"})", "", "reads are fine"},
      {"write_file", R"({"path": "src/a.c"})", "can't use write_file", "tools outside the role"},
      {"process", "{}", "can't use process", "no process tool"},
      {"edit_file", R"({"path": "src/deep/a.c"})", "", "a folder covers what is in it"},
      {"edit_file", R"({"path": ")" + (dir / "main.c") + R"("})", "", "absolute paths in scope"},
      {"edit_file", R"({"path": "other.c"})", kScope, "outside the scope"},
      {"edit_file", R"({"path": "src/../other.c"})", kScope, "no escaping with .."},
      {"edit_file", R"({"path": "srcx/a.c"})", kScope, "prefix isn't a folder"},
      {"bash", R"({"command": "ls src && grep -n x main.c"})", "", "read-only commands run"},
      {"bash", R"({"command": "make"})", "may only read", "builds are refused"},
      {"bash", R"({"command": "echo x > other.c"})", "may only read", "redirects are refused"},
  };
  for (const Use& u : uses) {
    const std::string said = p.refuse(u.tool, json::parse(u.input), dir.path);
    check(*u.refusal ? has(said, u.refusal) : said.empty(), u.what);
  }
}

}  // namespace

int main() {
  try {
    for (void (*test)() : {builtins, team_files, agent_roles, editing, list_search, agent_permissions, agent_options,
                           instruction_files, loading, switch_precedence, child_configs, task_requests, tool_definition, policies})
      test();
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
  }
  std::cout << "team tests passed\n";
  return 0;
}
