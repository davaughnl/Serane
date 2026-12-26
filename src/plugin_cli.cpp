#include "plugin_cli.hpp"

#include <unistd.h>

#include <cstdio>
#include <filesystem>

#include "agent.hpp"
#include "permissions.hpp"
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

bool confirm(Term& term, const std::string& question) { return ask_yes(term, ansi::yellow, question + " [y/N] "); }

// The words, each with `before` it, or `first` before the first one.
std::string spread(const std::vector<std::string>& words, const char* first, const char* before) {
  std::string out;
  for (const std::string& word : words) out += (out.empty() ? first : before) + word;
  return out;
}

std::string after_colon(const std::string& text) { return text.empty() ? "" : ": " + visible(text); }

// The lines that say what a plugin would add, by kind.
std::string line_for(const McpServerConfig& s) {
  const std::string does = s.type == "http" ? "connects to " + s.url : "runs " + s.command;
  return "MCP server " + visible(s.name) + " " + visible(does + spread(s.args, " ", " "));
}

std::string line_for(const Hook& h) {
  return std::string("hook ") + hook_event_name(h.event) + visible(spread(h.tools, " on ", ", "));
}

std::string line_for(const PluginCommand& c) { return "command " + visible(c.name) + after_colon(c.about); }

std::string line_for(const Skill& s) { return "skill " + visible(s.name) + ": " + visible(clip_text(s.description, 200)); }

// What a plugin is and everything it would add, one item per line.
void describe(Term& term, const Plugin& p) {
  term.styled(ansi::bold, visible(p.name));
  const std::string version = p.version.empty() ? "" : " " + visible(p.version);
  term.out(version + (p.project ? " (project)" : "") + after_colon(p.description) + "\n");
  const auto list = [&term](const auto& items) {
    for (const auto& item : items) term.out("  " + line_for(item) + "\n");
  };
  list(p.servers);
  list(p.hooks);
  list(p.commands);
  list(p.skills);
}

// Removed on scope exit unless `path` was cleared.
struct Staging {
  std::string path;
  ~Staging() {
    std::error_code ec;
    if (!path.empty()) fs::remove_all(path, ec);
  }
};

// ---- putting a plugin's files into a folder ----

bool is_git_source(const std::string& source) { return source.find("://") != source.npos || source.starts_with("git@"); }

// Clones `source`, a URL with an optional #branch or tag, into `to`, without its history or .git folder.
bool fetch(const std::string& source, const std::string& to, Term& term, std::string& error) {
  const size_t hash = source.find('#');
  const std::string url = source.substr(0, hash);
  std::vector<std::string> argv = {"git", "-c", "core.hooksPath=/dev/null", "clone", "--quiet", "--depth=1"};
  if (hash != source.npos) argv.push_back("--branch=" + source.substr(hash + 1));
  argv.insert(argv.end(), {"--", url, to});
  term.styled(ansi::dim, "fetching " + visible(url) + "\n");
  // Fetching transports only: git also has one that runs a command.
  const ProcResult r = run_process(argv, "/", kCloneMs, &g_cancel, {{"GIT_ALLOW_PROTOCOL", "https:ssh:file"}, {"GIT_TERMINAL_PROMPT", "0"}});
  if (!r.spawn_error.empty() || r.code != 0) {
    error = "git couldn't fetch it";
    if (r.timed_out) error += " in time";
    else error += ": " + (r.spawn_error.empty() ? r.output : r.spawn_error);
    return false;
  }
  std::error_code ec;
  fs::remove_all(to + "/.git", ec);
  return true;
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

// ---- installing ----

// A plugin being installed: fetched or copied into a folder of its own beside the others, which is removed
// unless it takes the plugin's name.
class Install {
 public:
  Install(const std::string& cwd, Term& term) : cwd_(cwd), term_(term) {}

  int run(const std::string& source, bool yes) {
    std::error_code ec;
    fs::create_directories(root_, ec);
    std::string temp = root_ + "/.new-XXXXXX";
    if (!mkdtemp(temp.data())) return fail("can't make a folder in " + root_);
    staging_.path = temp;

    if (!stage(source) || !read_whole(temp)) return fail(error_);
    const std::string to = root_ + "/" + plugin_.name;
    if (fs::exists(fs::symlink_status(to, ec)))
      return fail(plugin_.name + " is already installed; to replace it, remove it first: serane plugin remove " + plugin_.name);
    describe(term_, plugin_);
    warn(term_, warnings_);
    if (!yes && !can_ask_user()) return fail("not installed: there is no terminal to ask in; add -y to install without asking");
    if (!yes && !agreed()) return 1;
    return move_to(to);
  }

 private:
  // Reads the plugin in `dir`, and checks that all of it can be fingerprinted.
  bool read_whole(const std::string& dir) {
    plugin_ = {};
    warnings_.clear();
    return read_plugin(dir, cwd_, plugin_, error_, warnings_) && !plugin_digest(plugin_.dir, error_).empty();
  }

  // Puts the plugin at `source`, a folder or a git URL, into the empty staging folder.
  bool stage(const std::string& source) {
    if (is_git_source(source)) return fetch(source, staging_.path, term_, error_);
    // A folder is checked to be a plugin before it is copied. Its fingerprint is taken of the copy, which leaves .git out.
    return read_plugin(expand_home(source), cwd_, plugin_, error_, warnings_) && copy(plugin_.dir, staging_.path, error_);
  }

  bool agreed() {
    return confirm(term_, plugin_.servers.empty() ? "Install it?" : "Its MCP servers run on this machine as you. Install it?");
  }

  int move_to(const std::string& to) {
    std::error_code ec;
    fs::permissions(staging_.path, fs::perms::owner_all, ec);
    fs::rename(staging_.path, to, ec);
    if (ec) return fail("can't install it: " + ec.message());
    staging_.path.clear();
    term_.out("installed " + plugin_.name + " in " + visible(to) + "; new sessions use it\n");
    if (!plugin_.servers.empty() && fs::exists(to + "/package.json", ec) && !fs::exists(to + "/node_modules", ec))
      term_.styled(ansi::dim, "It has a package.json. If its server needs packages, run npm install in that folder.\n");
    return 0;
  }

  const std::string& cwd_;
  Term& term_;
  const std::string root_ = user_plugin_dir();
  Staging staging_;
  Plugin plugin_;
  std::vector<std::string> warnings_;
  std::string error_;
};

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
  if (!plugins || plugins->plugins().empty()) return term.out("no plugins (serane plugin add <folder or git URL> installs one)\n");
  for (const Plugin& p : plugins->plugins()) describe(term, p);
}

void print_skills(Term& term, const PluginSet* plugins) {
  const std::vector<Skill> skills = plugins ? plugins->skills() : std::vector<Skill>{};
  if (skills.empty()) return term.out("no skills (add <name>/SKILL.md to ~/.serane/skills or ./.serane/skills)\n");
  for (const Skill& s : skills) term.out(line_for(s) + "\n  " + visible(s.path) + "\n");
}

std::shared_ptr<const PluginSet> load_session_plugins(const std::string& cwd, Term& term, bool may_ask, bool with_plugins,
                                                      bool with_skills) {
  PluginOptions options;
  options.plugins = with_plugins;
  options.skills = with_skills;
  if (may_ask)
    options.trust_skills = [&term](const std::vector<Skill>& skills) {
      term.styled(ansi::yellow, "This project has skills, which instruct the model:\n");
      for (const Skill& s : skills) term.out("  " + line_for(s) + "\n");
      return ask_yes(term, ansi::dim, "  Trust this folder's skills? [y/N] ");
    };
  options.taken = is_command;
  if (may_ask)
    options.approve = [&term, &cwd](const Plugin& p) {
      term.styled(ansi::yellow, "This project has a plugin that is new, or has changed since you approved it:\n");
      describe(term, p);
      if (!confirm(term, "Use it? It can run commands on this machine and instruct the model.")) return false;
      forget_tool_rules(cwd, p.servers);  // they were allowed for what it ran before
      return true;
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
  if (args.size() == 2 && args[0] == "add") return Install(cwd, term).run(args[1], yes);
  if (args.size() == 2 && args[0] == "remove") return remove(args[1], term);
  if (args.empty() || (args.size() == 1 && args[0] == "list")) {
    print_plugins(term, load_session_plugins(cwd, term, false, true, false).get());
    return 0;
  }
  std::fputs("serane: use: serane plugin add <folder or git URL[#branch or tag]>, serane plugin list, or serane plugin remove <name>.\n"
             "To send a prompt that starts with it, use: serane -- plugin ...\n", stderr);
  return 2;
}

}  // namespace ax
