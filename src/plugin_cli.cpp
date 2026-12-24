#include "plugin_cli.hpp"

#include <unistd.h>

#include <cstdio>
#include <filesystem>

#include "agent.hpp"
#include "plugins.hpp"
#include "repl.hpp"
#include "run_process.hpp"
#include "term_ui.hpp"

namespace fs = std::filesystem;

namespace ax {

namespace {

constexpr long kCloneMs = 5 * 60 * 1000;

int fail(const std::string& why) {
  std::fflush(stdout);
  std::fprintf(stderr, "pikachu: %s\n", visible(why).c_str());
  return 1;
}

void warn(Term& term, const std::vector<std::string>& warnings) {
  for (const auto& w : warnings) term.styled(ansi::yellow, "warning: " + visible(w) + "\n");
}

bool confirm(Term& term, const std::string& question) {
  discard_pending_input();
  term.styled(ansi::yellow, question + " [y/N] ");
  std::string answer;
  const ReadResult r = read_line(answer);
  term.mark_line_start();
  return r == ReadResult::Line && (answer == "y" || answer == "Y" || answer == "yes");
}

void describe(Term& term, const Plugin& p) {
  term.styled(ansi::bold, visible(p.name));
  term.out((p.version.empty() ? "" : " " + visible(p.version)) + (p.project ? " (project)" : "") +
           (p.description.empty() ? "" : ": " + visible(p.description)) + "\n");
  for (const McpServerConfig& s : p.servers) {
    std::string runs = s.type == "http" ? "connects to " + s.url : "runs " + s.command;
    for (const std::string& a : s.args) runs += " " + a;
    term.out("  MCP server " + visible(s.name) + " " + visible(runs) + "\n");
  }
  for (const Hook& h : p.hooks) {
    std::string tools;
    for (const std::string& t : h.tools) tools += (tools.empty() ? " on " : ", ") + t;
    term.out(std::string("  hook ") + hook_event_name(h.event) + visible(tools) + "\n");
  }
  for (const PromptCommand& c : p.commands) term.out("  command " + visible(c.name) + (c.about.empty() ? "" : ": " + visible(c.about)) + "\n");
  for (const Skill& s : p.skills) term.out("  skill " + visible(s.name) + ": " + visible(clip_text(s.description, 200)) + "\n");
}

// A folder that is deleted unless what is in it was moved away.
struct Staging {
  std::string path;
  ~Staging() {
    std::error_code ec;
    if (!path.empty()) fs::remove_all(path, ec);
  }
};

bool fetch(const std::string& source, const std::string& to, Term& term, std::string& error) {
  const size_t hash = source.find('#');
  const std::string url = source.substr(0, hash);
  std::vector<std::string> argv = {"git", "-c", "core.hooksPath=/dev/null", "clone", "--quiet", "--depth=1"};
  if (hash != source.npos) argv.push_back("--branch=" + source.substr(hash + 1));
  argv.insert(argv.end(), {"--", url, to});
  term.styled(ansi::dim, "fetching " + visible(url) + "\n");
  // Only transports that fetch: git also has one that runs a command.
  const ProcResult r = run_process(argv, "/", kCloneMs, &g_cancel, {{"GIT_ALLOW_PROTOCOL", "https:ssh:file"}, {"GIT_TERMINAL_PROMPT", "0"}});
  if (r.spawn_error.empty() && r.code == 0) return true;
  error = "git couldn't fetch it" + (r.timed_out ? " in time" : r.spawn_error.empty() ? ": " + r.output : ": " + r.spawn_error);
  return false;
}

bool copy(const std::string& from, const std::string& to, std::string& error) {
  std::error_code ec;
  const fs::path source = fs::canonical(from, ec);
  for (const auto& entry : fs::directory_iterator(source, ec)) {
    if (entry.path().filename() == ".git") continue;
    fs::copy(entry.path(), fs::path(to) / entry.path().filename(), fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
    if (ec) break;
  }
  if (ec) error = "can't copy " + from + ": " + ec.message();
  return !ec;
}

int add(const std::string& source, const std::string& cwd, bool yes, Term& term) {
  const std::string root = user_plugin_dir();
  std::error_code ec;
  fs::create_directories(root, ec);
  std::string temp = root + "/.new-XXXXXX", error;
  if (!mkdtemp(temp.data())) return fail("can't make a folder in " + root);
  Staging staging{temp};

  std::vector<std::string> warnings;
  Plugin p;
  const bool remote = source.find("://") != source.npos || source.rfind("git@", 0) == 0;
  // A folder is checked before it is copied: it could be a large one that isn't a plugin.
  if (!remote && (!read_plugin(expand_home(source), cwd, p, error, warnings) || plugin_digest(p.dir, error).empty())) return fail(error);
  if (!(remote ? fetch(source, temp, term, error) : copy(p.dir, temp, error))) return fail(error);
  if (remote) fs::remove_all(temp + "/.git", ec);
  p = {};
  warnings.clear();
  if (!read_plugin(temp, cwd, p, error, warnings) || plugin_digest(temp, error).empty()) return fail(error);

  const std::string to = root + "/" + p.name;
  if (fs::exists(fs::symlink_status(to, ec))) return fail(p.name + " is already installed; to replace it, remove it first: pikachu plugin remove " + p.name);
  describe(term, p);
  warn(term, warnings);
  if (!yes) {
    if (!can_ask_user()) return fail("not installed: there is no terminal to ask in; add -y to install without asking");
    if (!confirm(term, p.servers.empty() ? "Install it?" : "Its MCP servers run on this machine as you. Install it?")) return 1;
  }
  fs::permissions(temp, fs::perms::owner_all, ec);
  fs::rename(temp, to, ec);
  if (ec) return fail("can't install it: " + ec.message());
  staging.path.clear();
  term.out("installed " + p.name + " in " + visible(to) + "; new sessions use it\n");
  if (!p.servers.empty() && fs::exists(to + "/package.json", ec) && !fs::exists(to + "/node_modules", ec))
    term.styled(ansi::dim, "It has a package.json. If its server needs packages, run npm install in that folder.\n");
  return 0;
}

int remove(const std::string& name, Term& term) {
  if (!valid_plugin_name(name)) return fail("that isn't a plugin's name: " + name);
  const std::string path = user_plugin_dir() + "/" + name;
  std::error_code ec;
  if (!fs::exists(fs::symlink_status(path, ec))) return fail("there is no plugin " + name + " in " + user_plugin_dir());
  fs::remove_all(path, ec);  // of a link, only the link
  if (ec) return fail("can't remove it: " + ec.message());
  term.out("removed " + name + "\n");
  return 0;
}

}  // namespace

void print_plugins(Term& term, const PluginSet* plugins) {
  if (!plugins) term.out("no plugins (pikachu plugin add <folder or git URL> installs one)\n");
  else for (const Plugin& p : plugins->plugins()) describe(term, p);
}

std::shared_ptr<const PluginSet> load_session_plugins(const std::string& cwd, Term& term, bool may_ask) {
  PluginOptions options;
  options.taken = [](const std::string& name) { return name == "/help" || is_command(name); };
  if (may_ask)
    options.approve = [&term](const Plugin& p) {
      term.styled(ansi::yellow, "This project has a plugin that is new, or has changed since you approved it:\n");
      describe(term, p);
      return confirm(term, "Use it? It can run commands on this machine and instruct the model.");
    };
  std::vector<std::string> warnings;
  auto plugins = load_plugins(cwd, options, warnings);
  warn(term, warnings);
  if (plugins)
    for (const Plugin& p : plugins->plugins())
      for (const PromptCommand& c : p.commands) add_session_command({c.name, c.about.empty() ? "from the plugin " + p.name : c.about});
  return plugins;
}

int plugin_cli(const std::vector<std::string>& args, const std::string& cwd, bool yes, Term& term) {
  if (args.size() == 2 && args[0] == "add") return add(args[1], cwd, yes, term);
  if (args.size() == 2 && args[0] == "remove") return remove(args[1], term);
  if (args.size() == 1 && args[0] == "list") {
    print_plugins(term, load_session_plugins(cwd, term, false).get());
    return 0;
  }
  std::fputs("pikachu: use: pikachu plugin add <folder or git URL[#branch or tag]>, pikachu plugin list, or pikachu plugin remove <name>.\n"
             "To send a prompt that starts with it, use: pikachu -- plugin ...\n", stderr);
  return 2;
}

}  // namespace ax
