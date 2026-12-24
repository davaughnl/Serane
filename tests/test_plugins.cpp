// Plugins: manifests, what they bring, approval of a project's, and commands' text.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

#include <unistd.h>

#include "plugins.hpp"

using namespace ax;
namespace fs = std::filesystem;

static void check(bool ok, const std::string& message) { if (!ok) throw std::runtime_error(message); }
static bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

static fs::path home, project;

static void write(const fs::path& path, const std::string& text) {
  fs::create_directories(path.parent_path());
  std::ofstream(path) << text;
}

static fs::path make_plugin(const fs::path& root, const std::string& name, const std::string& more = "") {
  const fs::path dir = root / ".pikachu/plugins" / name;
  write(dir / "plugin.json", "{\"name\": \"" + name + "\"" + more + "}");
  return dir;
}

static void reset() {
  for (const fs::path& p : {home, project}) fs::remove_all(p), fs::create_directories(p);
}

struct Load {
  std::vector<std::string> warnings;
  int asked = 0;
  std::shared_ptr<const PluginSet> set;
  Load(bool may_ask = false, bool answer = true) {
    PluginOptions o;
    o.taken = [](const std::string& n) { return n == "/undo"; };
    if (may_ask) o.approve = [&, answer](const Plugin&) { return ++asked, answer; };
    set = load_plugins(project.string(), o, warnings);
  }
  std::string warned() const {
    std::string all;
    for (const auto& w : warnings) all += w + "\n";
    return all;
  }
};

static void front_matter() {
  FrontMatter f = parse_front_matter("---\nname: \"a b\"\ndescription: >\n  one\n  two: 2\n---\nBody\n");
  check(f.get("name") == "a b" && f.get("description") == "one two: 2" && f.body == "Body\n", "a header is read");
  check(parse_front_matter("no header").body == "no header", "a file without a header is all body");
  check(parse_front_matter("---\nname: x\n").fields.empty(), "a header that isn't closed is text");
  check(parse_front_matter("---\r\nname: x\r\n---\r\nB").get("name") == "x", "Windows line ends");
}

static void arguments() {
  check(fill_arguments("Review $1 for $2.", "a.cpp bugs") == "Review a.cpp for bugs.", "words");
  check(fill_arguments("Do: $ARGUMENTS", "x $1 y") == "Do: x $1 y", "what was typed isn't filled in again");
  check(fill_arguments("Costs $100", "") == "Costs $100", "$100 isn't an argument");
  check(fill_arguments("Review.", "main.cpp") == "Review.\n\nmain.cpp", "added at the end if the text has no place for them");
  check(fill_arguments("a $3 b", "x") == "a  b", "one that is missing is empty");
}

static void contents() {
  reset();
  check(!Load().set, "no plugins is null");
  const fs::path dir = make_plugin(home, "tools", R"(, "mcpServers": {"tools": {"command": "./run", "args": ["x.js"]}, "web": {"url": "http://x/"}})");
  write(dir / "commands/review.md", "---\ndescription: Reviews\n---\nReview $1");
  write(dir / "commands/undo.md", "Undo it");
  write(dir / "commands/bad name.md", "x");
  write(dir / "skills/pdf/SKILL.md", "---\ndescription: Reads PDFs\n---\nSteps");
  write(dir / "skills/none/SKILL.md", "no description");
  write(home / "secret", "s");
  fs::create_directories(dir / "skills/leak");
  fs::create_symlink(home / "secret", dir / "skills/leak/SKILL.md");
  const Load l;
  check(l.set && l.set->plugins().size() == 1, "loaded: " + l.warned());
  const Plugin& p = l.set->plugins()[0];
  check(p.servers.size() == 2 && p.servers[0].name == "tools" && p.servers[1].name == "tools-web", "server names have the plugin's");
  check(p.servers[0].command == p.dir + "/run" && fs::equivalent(p.servers[0].cwd, dir), "a server starts in the plugin's folder");
  check(!p.servers[0].env.empty() && p.servers[0].env.back().second == project.string(), "and is told the project's");
  check(l.set->expand("/review a.cpp") == "Review a.cpp" && l.set->expand("/reviewer").empty() && l.set->expand("review").empty(), "commands");
  check(l.set->expand("/undo").empty() && l.set->expand("/tools:undo") == "Undo it", "a name that is taken gets the plugin's");
  check(p.skills.size() == 1 && has(l.set->skill_catalog(), "- pdf: Reads PDFs ("), "skills: " + l.set->skill_catalog());
  check(has(l.warned(), "bad name") && has(l.warned(), "none/SKILL.md"), "what is skipped is said: " + l.warned());
  write(dir / "skills/pdf/run.sh", "x");
  check(l.set->in_skill((dir / "skills/pdf/run.sh").string()), "files next to a skill are its own");
  fs::create_symlink(home / "secret", dir / "skills/pdf/link");
  check(!l.set->in_skill((dir / "skills/pdf/link").string()) && !l.set->in_skill((dir / "skills/pdf/../../plugin.json").string()) &&
            !l.set->in_skill((home / "secret").string()), "a link or .. out of it isn't");
}

static void answered_commands() {
  reset();
  make_plugin(home, "panes", R"(, "mcpServers": {"panes": {"command": "./run"}, "web": {"url": "http://x/"}}, "commands": [
    {"name": "diff", "description": "Shows it", "server": "panes"}, {"name": "undo", "server": "panes"}, {"name": "far", "server": "web"}, {"name": "a b", "server": "panes"}, {"name": "which"}])");
  const Load l;
  std::string args;
  const PluginCommand* c = l.set->answered("/diff  a b ", args);
  check(c && c->own_name == "diff" && c->server == "panes" && args == "a b" && l.set->expand("/diff").empty(), "a command that a server answers");
  c = l.set->answered("/panes:undo", args);
  check(c && c->own_name == "undo" && args.empty() && !l.set->answered("/undo", args), "a name that is taken; the server gets its own");
  check(l.set->plugins()[0].commands.size() == 2 && has(l.warned(), "/far") && has(l.warned(), "/which") && has(l.warned(), "its name"), "ones that can't work: " + l.warned());
}

static void hooks() {
  McpServerConfig s;
  s.name = "guard", s.source = "f", s.command = "x";
  auto parse = [&](const std::string& text, std::vector<McpServerConfig> servers, std::vector<Hook>& out) {
    std::string error;
    out.clear();
    return parse_hooks(json::parse(text), "guard", servers, out, error) ? std::string() : error;
  };
  std::vector<Hook> h;
  check(parse(R"([{"on": "pre_tool", "tools": ["bash", "mcp__*", "*_file"], "timeout": 2}, {"on": "stop"}])", {s}, h).empty() && h.size() == 2 &&
            h[0].timeout_ms == 2000 && h[0].server == "guard" && h[0].source == "f", "hooks are read");
  McpManager none;
  const HookRunner r(h, none);
  check(r.wants(HookEvent::PreTool, "bash") && r.wants(HookEvent::PreTool, "mcp__x__y") && r.wants(HookEvent::PreTool, "write_file") &&
            !r.wants(HookEvent::PreTool, "search") && !r.wants(HookEvent::PostTool, "bash") && r.wants(HookEvent::Stop), "which calls they want");
  const auto answers = r.run(HookEvent::PreTool, {}, "bash", nullptr);
  check(answers.size() == 1 && !answers[0].error.empty(), "no server is an error, not silence");
  McpServerConfig other = s, web = s;
  other.name = "guard-b", web.type = "http";
  check(parse(R"([{"on": "stop", "server": "b"}])", {s, other}, h).empty() && h[0].server == "guard-b", "a server by its name in the plugin");
  const std::pair<const char*, std::vector<McpServerConfig>> bad[] = {
      {R"({})", {s}}, {R"([{"on": "before_tool"}])", {s}}, {R"([{"on": "pre_tool", "tools": ["Bash"]}])", {s}}, {R"([{"on": "pre_tool", "tools": []}])", {s}},
      {R"([{"on": "stop", "tools": ["bash"]}])", {s}}, {R"([{"on": "stop", "timeout": 0}])", {s}}, {R"([{"on": "stop", "tool": "x"}])", {s}},
      {R"([{"on": "stop"}])", {}}, {R"([{"on": "stop"}])", {s, other}}, {R"([{"on": "stop"}])", {web}}, {R"([{"on": "stop", "server": "z"}])", {s}}};
  for (const auto& [text, servers] : bad) check(!parse(text, servers, h).empty(), std::string("refused: ") + text);
}

static void bad_manifests() {
  reset();
  make_plugin(home, "guard", R"(, "hooks": [{"on": "pre_tool"}])");
  make_plugin(home, "Bad");
  write(home / ".pikachu/plugins/other/plugin.json", R"({"name": "name"})");
  write(home / ".pikachu/plugins/broken/plugin.json", "{");
  fs::create_directories(home / ".pikachu/plugins/empty");
  const Load l;
  check(!l.set && l.warnings.size() == 5, "none of these load: " + l.warned());
  check(has(l.warned(), "pre_tool hook"), "a plugin whose hooks can't work is refused, not half used: " + l.warned());
}

static void approval() {
  reset();
  const fs::path dir = make_plugin(project, "team");
  write(dir / "server.js", "1");
  Load l;
  check(!l.set && has(l.warned(), "haven't approved"), "a project's plugin isn't used unasked");
  Load no(true, false);
  check(!no.set && no.asked == 1, "or when the user says no");
  Load yes(true);
  check(yes.set && yes.asked == 1 && yes.set->plugins()[0].project, "it is when they say yes");
  check(Load().set != nullptr, "and from then on");
  write(dir / "server.js", "2");
  check(!Load().set, "until any file changes");
  write(dir / "server.js", "1");
  check(Load().set != nullptr, "what was approved is still approved");
  fs::permissions(dir / "server.js", fs::perms::owner_exec, fs::perm_options::add);
  check(!Load().set, "becoming a program is a change");
  fs::permissions(dir / "server.js", fs::perms::owner_exec, fs::perm_options::remove);
  write(dir / "new/file", "");
  check(!Load().set, "so is a new file");
  fs::remove_all(dir / "new");
  check(Load().set != nullptr, "back to what was approved");
  fs::create_symlink("server.js", dir / "alias");
  check(Load(true).set != nullptr, "a link inside the plugin is fine");
  fs::create_symlink(project, dir / "out");
  Load out(true);
  check(!out.set && out.asked == 0 && has(out.warned(), "leads out"), "one that leads out can't be approved");
  fs::remove(dir / "out");
  make_plugin(home, "team");
  Load both(true);
  check(both.set && both.set->plugins().size() == 1 && !both.set->plugins()[0].project, "the user's own wins over the project's");
}

int main() {
  std::string tmpl = (fs::temp_directory_path() / "pikachu-plugins-XXXXXX").string();
  if (!mkdtemp(tmpl.data())) return 1;
  const fs::path work = fs::canonical(tmpl);
  home = work / "home", project = work / "project";
  setenv("HOME", home.c_str(), 1);
  int rc = 0;
  try {
    front_matter();
    arguments();
    contents();
    answered_commands();
    hooks();
    bad_manifests();
    approval();
    std::cout << "plugins: ok\n";
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    rc = 1;
  }
  fs::remove_all(work);
  return rc;
}
