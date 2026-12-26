// Asks the user's shell for its environment and adopts what this process is missing.
#include "login_env.hpp"

#include <pwd.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string_view>
#include <vector>

#include "provider.hpp"
#include "rpc.hpp"
#include "run_process.hpp"
#include "tools.hpp"
#include "util.hpp"

namespace ax {
namespace {

// The absolute folders in a PATH. An empty or relative entry would run programs from the workspace.
std::vector<std::string> split_path(const std::string& s) {
  std::vector<std::string> out;
  std::string_view rest = s;
  while (!rest.empty()) {
    const std::string_view dir = rest.substr(0, rest.find(':'));
    if (dir.starts_with('/')) out.emplace_back(dir);
    rest.remove_prefix(std::min(rest.size(), dir.size() + 1));
  }
  return out;
}

bool system_folder(const std::string& dir) {
  static const std::set<std::string> system = {"/usr/local/sbin", "/usr/local/bin", "/usr/sbin",
                                               "/usr/bin",        "/sbin",          "/bin"};
  return system.count(dir) > 0;
}

// The folders as a PATH, each where it first appears.
std::string join_path(const std::vector<std::string>& dirs) {
  std::string out;
  std::set<std::string> seen;
  for (const std::string& d : dirs) {
    if (!seen.insert(d).second) continue;
    if (!out.empty()) out += ':';
    out += d;
  }
  return out;
}

bool valid_name(const std::string& s) {
  const auto part = [](unsigned char c) { return std::isalnum(c) || c == '_'; };
  return !s.empty() && !std::isdigit(static_cast<unsigned char>(s[0])) && std::all_of(s.begin(), s.end(), part);
}

// One NAME=value entry, if it is one.
void read_variable(std::string_view entry, EnvList& vars) {
  const size_t eq = entry.find('=');
  if (eq == entry.npos) return;
  const std::string name(entry.substr(0, eq));
  if (valid_name(name)) vars.emplace_back(name, entry.substr(eq + 1));
}

// These describe the shell that was run, not the user's setup.
bool about_the_shell(const std::string& name) {
  static const std::set<std::string> names = {"PWD", "OLDPWD", "SHLVL", "_", "TERM", "COLUMNS", "LINES"};
  return names.count(name) > 0;
}

// The variables that choose a model provider and sign in to it.
class ProviderSettings {
 public:
  bool includes(const std::string& name) const {
    return name.starts_with("ANTHROPIC_") || name == "SERANE_PROVIDER" ||
           std::find(names_.begin(), names_.end(), name) != names_.end();
  }
  // Whether this process has any of them already.
  bool any_set() const {
    return std::any_of(names_.begin(), names_.end(), [](const std::string& name) { return std::getenv(name.c_str()); });
  }

 private:
  const std::vector<std::string> names_ = provider_variables();
};

std::string user_shell() {
  const std::string shell = env_value("SHELL");
  if (shell.starts_with('/')) return shell;
  const passwd* pw = getpwuid(getuid());
  return pw && pw->pw_shell && pw->pw_shell[0] == '/' ? pw->pw_shell : "/bin/sh";
}

std::set<std::string> adopted;  // set by load_login_env, so a newer capture may replace them

// What the login environment came from: the shell and its startup files, by size and modification time.
std::string startup_stamp() {
  const std::string home = expand_home("~") + "/", own = env_value("ZDOTDIR");
  std::string out = user_shell();
  const auto add = [&out](const std::string& path) {
    std::error_code time_error, size_error;
    const auto time = std::filesystem::last_write_time(path, time_error);
    const auto size = std::filesystem::file_size(path, size_error);
    if (!time_error && !size_error)
      out += "|" + path + ":" + std::to_string(time.time_since_epoch().count()) + ":" + std::to_string(size);
  };
  for (const char* name : {".profile", ".bash_profile", ".bash_login", ".bashrc", ".zshenv", ".zprofile", ".zshrc",
                           ".zlogin", ".config/fish/config.fish"}) {
    add(home + name);
    if (own.starts_with('/') && name[1] == 'z') add(own + "/" + name);
  }
  for (const char* path : {"/etc/profile", "/etc/bash.bashrc", "/etc/zshenv", "/etc/zprofile", "/etc/zshrc", "/etc/environment"})
    add(path);
  return out;
}

// The capture commands use, and the startup files it was made from.
struct Captured {
  std::mutex mu;
  std::string stamp;
  EnvList changes;
} captured;

}  // namespace

// The login shell's folders come before the system ones, and after the others this process already has.
std::string merge_path(const std::string& current, const std::string& login) {
  const std::vector<std::string> ours = split_path(current), theirs = split_path(login);
  const std::set<std::string> have(ours.begin(), ours.end());
  if (std::all_of(theirs.begin(), theirs.end(), [&](const std::string& d) { return have.count(d) > 0; }))
    return current;

  std::vector<std::string> order;
  std::copy_if(ours.begin(), ours.end(), std::back_inserter(order), [](const std::string& d) { return !system_folder(d); });
  order.insert(order.end(), theirs.begin(), theirs.end());
  order.insert(order.end(), ours.begin(), ours.end());
  return join_path(order);
}

bool parse_env_dump(const std::string& output, const std::string& marker, EnvList& out) {
  const size_t first = output.find(marker), last = output.rfind(marker);
  if (first == std::string::npos || last < first + marker.size()) return false;
  EnvList vars;
  // Between the marks are NUL-ended NAME=value entries.
  std::string_view rest = std::string_view(output).substr(first + marker.size(), last - first - marker.size());
  for (size_t end; !rest.empty(); rest.remove_prefix(end + 1)) {
    end = rest.find('\0');
    if (end == rest.npos) return false;
    read_variable(rest.substr(0, end), vars);
  }
  if (vars.empty()) return false;
  out = std::move(vars);
  return true;
}

EnvList login_env_changes(const EnvList& login) {
  const ProviderSettings api;
  const bool have_api = api.any_set();
  EnvList out;
  for (const auto& [name, value] : login) {
    const char* current = std::getenv(name.c_str());
    if (name == "PATH") {
      std::string merged = merge_path(current ? current : "", value);
      if (!current || merged != current) out.emplace_back(name, std::move(merged));
      continue;
    }
    const bool taken = (current && !adopted.count(name)) || about_the_shell(name) || (have_api && api.includes(name));
    if (!taken) out.emplace_back(name, value);
  }
  return out;
}

namespace {

// The environment a login shell ends up with, or nothing if it couldn't say.
std::optional<EnvList> shell_env(const std::string& shell, const std::string& home, const EnvList& keys,
                                 const std::string& id, bool interactive, const std::atomic<bool>* cancel) {
  constexpr long kInteractiveMs = 5000, kLoginOnlyMs = 2000;
  // The command has the marker in two pieces, so a shell that prints its commands can't fake it.
  const std::string mark = "printf %s%s AXENV " + id;
  std::vector<std::string> argv = {shell, "-l"};
  if (interactive) argv.push_back("-i");
  argv.insert(argv.end(), {"-c", mark + "; /usr/bin/env -0; " + mark});
  // In its own session: an interactive shell would otherwise try to take over our terminal.
  const ProcResult result =
      run_process(argv, home, interactive ? kInteractiveMs : kLoginOnlyMs, cancel, keys, {}, true);
  EnvList login;
  if (!result.spawn_error.empty() || result.dropped || !parse_env_dump(result.output, "AXENV" + id, login))
    return std::nullopt;
  return login;
}

}  // namespace

namespace {

// The login shell's environment, or nothing if it didn't say.
std::optional<EnvList> ask_shell(const std::atomic<bool>* cancel) {
  const std::string home = expand_home("~");
  if (!home.starts_with('/')) return std::nullopt;
  const std::string shell = user_shell();

  // Startup files may check these, for example to fetch a key only if there isn't one.
  EnvList keys;
  for (const std::string& name : provider_keys())
    if (const char* value = std::getenv(name.c_str())) keys.emplace_back(name, value);

  // Many people set PATH in the interactive startup file (.zshrc, .bashrc), but
  // that file may need a terminal, so fall back to the login files alone.
  const std::string id = std::to_string(std::random_device{}());
  std::optional<EnvList> login = shell_env(shell, home, keys, id, true, cancel);
  if (!login && !(cancel && cancel->load())) login = shell_env(shell, home, keys, id, false, cancel);
  return login;
}

}  // namespace

bool load_login_env() {
  const std::string stamp = startup_stamp();
  const std::optional<EnvList> login = ask_shell(nullptr);
  captured.stamp = stamp;  // commands inherit what is set here, so none asks again until a startup file changes
  if (!login) return false;
  for (const auto& [name, value] : login_env_changes(*login)) {
    if (name != "PATH") adopted.insert(name);
    setenv(name.c_str(), value.c_str(), 1);
  }
  return true;
}

EnvList command_login_env(const std::atomic<bool>* cancel) {
  std::lock_guard<std::mutex> lock(captured.mu);
  const std::string stamp = startup_stamp();
  if (stamp == captured.stamp) return captured.changes;
  const std::optional<EnvList> login = ask_shell(cancel);
  if (cancel && cancel->load()) return {};  // ask again next time
  EnvList changes;
  if (login) {
    const std::vector<std::string> held = withheld_keys();
    for (auto& entry : login_env_changes(*login))
      if (std::find(held.begin(), held.end(), entry.first) == held.end() && entry.first != "SERANE_CALLS")
        changes.push_back(std::move(entry));
  }
  captured.stamp = stamp;
  captured.changes = changes;
  return changes;
}

}  // namespace ax
