// Plugins: manifests, what they bring, approval of a project's, and commands' text.
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>

#include "expect.hpp"
#include "plugins.hpp"

using namespace ax;
using expect::has;
using expect::ok;
using expect::require;
namespace fs = std::filesystem;

namespace {

fs::path home, project;

void write(const fs::path& path, const std::string& text) {
  fs::create_directories(path.parent_path());
  std::ofstream(path) << text;
}

fs::path make_plugin(const fs::path& root, const std::string& name, const std::string& more = "") {
  const fs::path dir = root / ".serane/plugins" / name;
  write(dir / "plugin.json", "{\"name\": \"" + name + "\"" + more + "}");
  return dir;
}

void reset() {
  for (const fs::path& p : {home, project}) {
    fs::remove_all(p);
    fs::create_directories(p);
  }
}

// One load of the plugins, as serane would do it at startup. Without an answer, nobody can be asked.
struct Load {
  std::vector<std::string> warnings;
  int asked = 0;
  std::shared_ptr<const PluginSet> set;

  explicit Load(std::optional<bool> answer = {}) {
    PluginOptions o;
    o.taken = [](const std::string& n) { return n == "/undo"; };
    if (answer)
      o.approve = [this, answer](const Plugin&) {
        ++asked;
        return *answer;
      };
    set = load_plugins(project.string(), o, warnings);
  }
  std::string warned() const {
    std::string all;
    for (const auto& w : warnings) all += w + "\n";
    return all;
  }
};

void front_matter() {
  const FrontMatter f = parse_front_matter("---\nname: \"a b\"\ndescription: >\n  one\n  two: 2\n---\nBody\n");
  ok(f.get("name") == "a b" && f.get("description") == "one two: 2" && f.body == "Body\n", "a header is read");
  ok(parse_front_matter("no header").body == "no header", "a file without a header is all body");
  ok(parse_front_matter("---\nname: x\n").fields.empty(), "a header that isn't closed is text");
  ok(parse_front_matter("---\r\nname: x\r\n---\r\nB").get("name") == "x", "Windows line ends");
}

void arguments() {
  struct Fill {
    const char *text, *typed, *result, *what;
  };
  for (const Fill& f : {Fill{"Review $1 for $2.", "a.cpp bugs", "Review a.cpp for bugs.", "words"},
                        Fill{"Do: $ARGUMENTS", "x $1 y", "Do: x $1 y", "what was typed isn't filled in again"},
                        Fill{"Costs $100", "", "Costs $100", "$100 isn't an argument"},
                        Fill{"Review.", "main.cpp", "Review.\n\nmain.cpp", "added at the end without a place for them"},
                        Fill{"a $3 b", "x", "a  b", "one that is missing is empty"}})
    ok(fill_arguments(f.text, f.typed) == f.result, f.what);
}

void contents() {
  reset();
  ok(!Load().set, "no plugins is null");
  const fs::path dir = make_plugin(
      home, "tools",
      R"(, "mcpServers": {"tools": {"command": "./run", "args": ["x.js"]}, "web": {"url": "http://x/"}})");
  const std::pair<const char*, const char*> files[] = {
      {"commands/review.md", "---\ndescription: Reviews\n---\nReview $1"},
      {"commands/undo.md", "Undo it"},
      {"commands/bad name.md", "x"},
      {"skills/pdf/SKILL.md", "---\ndescription: Reads PDFs\n---\nSteps"},
      {"skills/none/SKILL.md", "no description"}};
  for (const auto& [rel, text] : files) write(dir / rel, text);
  write(home / "secret", "s");
  fs::create_directories(dir / "skills/leak");
  fs::create_symlink(home / "secret", dir / "skills/leak/SKILL.md");

  const Load l;
  require(l.set && l.set->plugins().size() == 1, "loaded: " + l.warned());
  const Plugin& p = l.set->plugins()[0];
  require(p.servers.size() == 2, "two servers");
  ok(p.servers[0].name == "tools" && p.servers[1].name == "tools-web", "server names have the plugin's");
  ok(p.servers[0].command == p.dir + "/run" && fs::equivalent(p.servers[0].cwd, dir),
     "a server starts in the plugin's folder");
  ok(!p.servers[0].env.empty() && p.servers[0].env.back().second == project.string(), "and is told the project's");

  ok(l.set->expand("/review a.cpp") == "Review a.cpp", "a command");
  ok(l.set->expand("/reviewer").empty() && l.set->expand("review").empty(), "only its whole name, with the slash");
  ok(l.set->expand("/undo").empty() && l.set->expand("/tools:undo") == "Undo it", "a name that is taken gets the plugin's");
  ok(p.skills.size() == 1 && has(l.set->skill_catalog(), "- pdf: Reads PDFs ("), "skills: " + l.set->skill_catalog());
  ok(has(l.warned(), "bad name") && has(l.warned(), "none/SKILL.md"), "what is skipped is said: " + l.warned());

  write(dir / "skills/pdf/run.sh", "x");
  ok(l.set->in_skill((dir / "skills/pdf/run.sh").string()), "files next to a skill are its own");
  fs::create_symlink(home / "secret", dir / "skills/pdf/link");
  for (const fs::path& outside : {dir / "skills/pdf/link", dir / "skills/pdf/../../plugin.json", home / "secret"})
    ok(!l.set->in_skill(outside.string()), "a link or .. out of it isn't: " + outside.string());
}

void answered_commands() {
  reset();
  make_plugin(home, "panes",
              R"(, "mcpServers": {"panes": {"command": "./run"}, "web": {"url": "http://x/"}}, "commands": [
    {"name": "diff", "description": "Shows it", "server": "panes"}, {"name": "undo", "server": "panes"},
    {"name": "far", "server": "web"}, {"name": "a b", "server": "panes"}, {"name": "which"}])");
  const Load l;
  require(l.set != nullptr, "loaded: " + l.warned());
  std::string args;
  const PluginCommand* diff = l.set->answered("/diff  a b ", args);
  ok(diff && diff->own_name == "diff" && diff->server == "panes" && args == "a b", "a command that a server answers");
  ok(l.set->expand("/diff").empty(), "and no text");
  const PluginCommand* undo = l.set->answered("/panes:undo", args);
  ok(undo && undo->own_name == "undo" && args.empty(), "a name that is taken; the server gets its own");
  ok(!l.set->answered("/undo", args), "the taken name stays taken");
  ok(l.set->plugins()[0].commands.size() == 2, "the others can't work");
  for (const char* part : {"/far", "/which", "its name"}) ok(has(l.warned(), part), "said why: " + l.warned());
}

McpServerConfig server(const std::string& name) {
  McpServerConfig s;
  s.name = name;
  s.source = "f";
  s.command = "x";
  return s;
}

// The hooks a plugin named "guard" with these servers may declare; `error` says why not.
std::vector<Hook> hooks_in(const std::string& text, std::vector<McpServerConfig> servers, std::string& error) {
  std::vector<Hook> out;
  error.clear();
  if (parse_hooks(json::parse(text), "guard", servers, out, error)) error.clear();
  return out;
}

void hooks_are_read() {
  std::string error;
  const auto hooks =
      hooks_in(R"([{"on": "pre_tool", "tools": ["bash", "mcp__*", "*_file"], "timeout": 2}, {"on": "stop"}])",
               {server("guard")}, error);
  require(error.empty() && hooks.size() == 2, "hooks are read: " + error);
  ok(hooks[0].timeout_ms == 2000 && hooks[0].server == "guard" && hooks[0].source == "f", "with their settings");

  McpManager none;
  const HookRunner runner(hooks, none);
  for (const char* tool : {"bash", "mcp__x__y", "write_file"}) ok(runner.wants(HookEvent::PreTool, tool), tool);
  ok(!runner.wants(HookEvent::PreTool, "search") && !runner.wants(HookEvent::PostTool, "bash"), "and no others");
  ok(runner.wants(HookEvent::Stop), "stop");
  const auto answers = runner.run(HookEvent::PreTool, {}, "bash", nullptr);
  ok(answers.size() == 1 && !answers[0].error.empty(), "no server is an error, not silence");

  const auto named = hooks_in(R"([{"on": "stop", "server": "b"}])", {server("guard"), server("guard-b")}, error);
  ok(error.empty() && !named.empty() && named[0].server == "guard-b", "a server by its name in the plugin");
}

void bad_hooks_are_refused() {
  const McpServerConfig stdio = server("guard"), second = server("guard-b");
  McpServerConfig web = stdio;
  web.type = "http";
  const std::pair<const char*, std::vector<McpServerConfig>> bad[] = {
      {R"({})", {stdio}},
      {R"([{"on": "before_tool"}])", {stdio}},
      {R"([{"on": "pre_tool", "tools": ["Bash"]}])", {stdio}},
      {R"([{"on": "pre_tool", "tools": []}])", {stdio}},
      {R"([{"on": "stop", "tools": ["bash"]}])", {stdio}},
      {R"([{"on": "stop", "timeout": 0}])", {stdio}},
      {R"([{"on": "stop", "tool": "x"}])", {stdio}},
      {R"([{"on": "stop"}])", {}},
      {R"([{"on": "stop"}])", {stdio, second}},
      {R"([{"on": "stop"}])", {web}},
      {R"([{"on": "stop", "server": "z"}])", {stdio}}};
  for (const auto& [text, servers] : bad) {
    std::string error;
    hooks_in(text, servers, error);
    ok(!error.empty(), std::string("refused: ") + text);
  }
}

void bad_manifests() {
  reset();
  make_plugin(home, "guard", R"(, "hooks": [{"on": "pre_tool"}])");
  make_plugin(home, "Bad");
  write(home / ".serane/plugins/other/plugin.json", R"({"name": "name"})");
  write(home / ".serane/plugins/broken/plugin.json", "{");
  fs::create_directories(home / ".serane/plugins/empty");
  const Load l;
  ok(!l.set && l.warnings.size() == 5, "none of these load: " + l.warned());
  ok(has(l.warned(), "pre_tool hook"), "a plugin whose hooks can't work is refused, not half used: " + l.warned());
}

// A project's plugin needs the user's yes, which holds only while its files stay as they were.
void approval() {
  reset();
  const fs::path dir = make_plugin(project, "team"), script = dir / "server.js";
  write(script, "1");
  {
    const Load unasked;
    ok(!unasked.set && has(unasked.warned(), "haven't approved"), "a project's plugin isn't used unasked");
  }
  const Load no(false);
  ok(!no.set && no.asked == 1, "or when the user says no");
  const Load yes(true);
  ok(yes.set && yes.asked == 1 && yes.set->plugins()[0].project, "it is when they say yes");

  auto loads = [] { return Load().set != nullptr; };
  ok(loads(), "and from then on");
  write(script, "2");
  ok(!loads(), "until any file changes");
  write(script, "1");
  ok(loads(), "what was approved is still approved");
  fs::permissions(script, fs::perms::owner_exec, fs::perm_options::add);
  ok(!loads(), "becoming a program is a change");
  fs::permissions(script, fs::perms::owner_exec, fs::perm_options::remove);
  write(dir / "new/file", "");
  ok(!loads(), "so is a new file");
  fs::remove_all(dir / "new");
  ok(loads(), "back to what was approved");

  fs::create_symlink("server.js", dir / "alias");
  ok(Load(true).set != nullptr, "a link inside the plugin is fine");
  fs::create_symlink(project, dir / "out");
  const Load out(true);
  ok(!out.set && out.asked == 0 && has(out.warned(), "leads out"), "one that leads out can't be approved");
  fs::remove(dir / "out");

  make_plugin(home, "team");
  const Load both(true);
  ok(both.set && both.set->plugins().size() == 1 && !both.set->plugins()[0].project,
     "the user's own wins over the project's");
}

}  // namespace

int main() {
  std::string tmpl = (fs::temp_directory_path() / "serane-plugins-XXXXXX").string();
  if (!mkdtemp(tmpl.data())) return 1;
  const fs::path work = fs::canonical(tmpl);
  home = work / "home";
  project = work / "project";
  setenv("HOME", home.c_str(), 1);
  const int rc = expect::run("plugin", {{"front matter", front_matter},
                                        {"arguments", arguments},
                                        {"contents", contents},
                                        {"answered commands", answered_commands},
                                        {"hooks", hooks_are_read},
                                        {"bad hooks", bad_hooks_are_refused},
                                        {"bad manifests", bad_manifests},
                                        {"approval", approval}});
  fs::remove_all(work);
  return rc;
}
