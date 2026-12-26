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
  std::fprintf(stderr, "serane: %s\n", visible(why).c_str());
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

// The words, each with `before` it, or `first` before the first one.
std::string spread(const std::vector<std::string>& words, const char* first, const char* before) {
  std::string out;
  for (const std::string& word : words) out += (out.empty() ? first : before) + word;
  return out;
}

std::string runs(const McpServerConfig& s) {
  return (s.type == "http" ? "connects to " + s.url : "runs " + s.command) + spread(s.args, " ", " ");
}

std::string after_colon(const std::string& text) { return text.empty() ? "" : ": " + visible(text); }

// What a plugin is and everything it would add, one item per line.
void describe(Term& term, const Plugin& p) {
  term.styled(ansi::bold, visible(p.name));
  const std::string version = p.version.empty() ? "" : " " + visible(p.version);
  term.out(version + (p.project ? " (project)" : "") + after_colon(p.description) + "\n");
  const auto item = [&term](const std::string& line) { term.out("  " + line + "\n"); };
  for (const McpServerConfig& s : p.servers) item("MCP server " + visible(s.name) + " " + visible(runs(s)));
  for (const Hook& h : p.hooks) item(std::string("hook ") + hook_event_name(h.event) + visible(spread(h.tools, " on ", ", ")));
  for (const PluginCommand& c : p.commands) item("command " + visible(c.name) + after_colon(c.about));
  for (const Skill& s : p.skills) item("skill " + visible(s.name) + ": " + visible(clip_text(s.description, 200)));
}

// Removed on scope exit unless `path` was cleared.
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
  // Fetching transports only: git also has one that runs a command.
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

// Reads the plugin in `dir`, and checks that all of it can be fingerprinted.
bool read_whole(const std::string& dir, const std::string& cwd, Plugin& p, std::string& error, std::vector<std::string>& warnings) {
  p = {};
  warnings.clear();
  return read_plugin(dir, cwd, p, error, warnings) && !plugin_digest(p.dir, error).empty();
}

// Puts the plugin at `source`, a folder or a git URL, into the empty folder `to`.
bool stage(const std::string& source, const std::string& to, const std::string& cwd, Term& term, std::string& error) {
  if (source.find("://") != source.npos || source.starts_with("git@")) {
    if (!fetch(source, to, term, error)) return false;
    std::error_code ec;
    fs::remove_all(to + "/.git", ec);
    return true;
  }
  // A folder is checked before it is copied: it could be a large one that isn't a plugin.
  Plugin p;
  std::vector<std::string> warnings;
  return read_whole(expand_home(source), cwd, p, error, warnings) && copy(p.dir, to, error);
}

// Whether the user agrees to install what was just described. `status` is what to exit with if not.
bool agreed(const Plugin& p, bool yes, Term& term, int& status) {
  if (yes) return true;
  if (!can_ask_user()) {
    status = fail("not installed: there is no terminal to ask in; add -y to install without asking");
    return false;
  }
  status = 1;
  return confirm(term, p.servers.empty() ? "Install it?" : "Its MCP servers run on this machine as you. Install it?");
}

int add(const std::string& source, const std::string& cwd, bool yes, Term& term) {
  const std::string root = user_plugin_dir();
  std::error_code ec;
  fs::create_directories(root, ec);
  std::string temp = root + "/.new-XXXXXX", error;
  if (!mkdtemp(temp.data())) return fail("can't make a folder in " + root);
  Staging staging{temp};

  Plugin p;
  std::vector<std::string> warnings;
  if (!stage(source, temp, cwd, term, error) || !read_whole(temp, cwd, p, error, warnings)) return fail(error);
  const std::string to = root + "/" + p.name;
  if (fs::exists(fs::symlink_status(to, ec))) return fail(p.name + " is already installed; to replace it, remove it first: serane plugin remove " + p.name);
  describe(term, p);
  warn(term, warnings);
  if (int status = 0; !agreed(p, yes, term, status)) return status;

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
  if (!plugins) return term.out("no plugins (serane plugin add <folder or git URL> installs one)\n");
  for (const Plugin& p : plugins->plugins()) describe(term, p);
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
      for (const PluginCommand& c : p.commands) add_session_command({c.name, c.about.empty() ? "from the plugin " + p.name : c.about});
  return plugins;
}

int plugin_cli(const std::vector<std::string>& args, const std::string& cwd, bool yes, Term& term) {
  if (args.size() == 2 && args[0] == "add") return add(args[1], cwd, yes, term);
  if (args.size() == 2 && args[0] == "remove") return remove(args[1], term);
  if (args.size() == 1 && args[0] == "list") {
    print_plugins(term, load_session_plugins(cwd, term, false).get());
    return 0;
  }
  std::fputs("serane: use: serane plugin add <folder or git URL[#branch or tag]>, serane plugin list, or serane plugin remove <name>.\n"
             "To send a prompt that starts with it, use: serane -- plugin ...\n", stderr);
  return 2;
}

}  // namespace ax
