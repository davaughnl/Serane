// Asks the user's shell for its environment and adopts what this process is missing.
#include "login_env.hpp"

#include <pwd.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iterator>
#include <optional>
#include <random>
#include <set>
#include <vector>

#include "provider.hpp"
#include "run_process.hpp"
#include "tools.hpp"
#include "util.hpp"

namespace ax {
namespace {

std::vector<std::string> split_path(const std::string& s) {
  std::vector<std::string> out;
  for (size_t pos = 0, end = 0; pos <= s.size(); pos = end + 1) {
    end = std::min(s.find(':', pos), s.size());
    // An empty or relative entry would run programs from the workspace.
    if (end > pos && s[pos] == '/') out.push_back(s.substr(pos, end - pos));
  }
  return out;
}

bool valid_name(const std::string& s) {
  return !s.empty() && !std::isdigit(static_cast<unsigned char>(s[0])) &&
         std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isalnum(c) || c == '_'; });
}

std::string user_shell() {
  const std::string shell = env_value("SHELL");
  if (shell.starts_with('/')) return shell;
  const passwd* pw = getpwuid(getuid());
  return pw && pw->pw_shell && pw->pw_shell[0] == '/' ? pw->pw_shell : "/bin/sh";
}

}  // namespace

// The login shell's folders come before the system ones, and after the others this process already has.
std::string merge_path(const std::string& current, const std::string& login) {
  static const std::set<std::string> system = {"/usr/local/sbin", "/usr/local/bin", "/usr/sbin",
                                               "/usr/bin",        "/sbin",          "/bin"};
  const std::vector<std::string> ours = split_path(current), theirs = split_path(login);
  const std::set<std::string> have(ours.begin(), ours.end());
  if (std::all_of(theirs.begin(), theirs.end(), [&](const std::string& d) { return have.count(d) > 0; }))
    return current;

  std::vector<std::string> order;
  std::copy_if(ours.begin(), ours.end(), std::back_inserter(order),
               [&](const std::string& d) { return !system.count(d); });
  order.insert(order.end(), theirs.begin(), theirs.end());
  order.insert(order.end(), ours.begin(), ours.end());

  std::string out;
  std::set<std::string> seen;
  for (const std::string& d : order)
    if (seen.insert(d).second) out += (out.empty() ? "" : ":") + d;
  return out;
}

bool parse_env_dump(const std::string& output, const std::string& marker, EnvList& out) {
  const size_t first = output.find(marker), last = output.rfind(marker);
  if (first == std::string::npos || last < first + marker.size()) return false;
  EnvList vars;
  // Between the marks are NUL-ended NAME=value entries.
  std::string_view rest = std::string_view(output).substr(first + marker.size(), last - first - marker.size());
  while (!rest.empty()) {
    const size_t end = rest.find('\0');
    if (end == rest.npos) return false;
    const std::string_view entry = rest.substr(0, end);
    rest.remove_prefix(end + 1);
    const size_t eq = entry.find('=');
    if (eq == entry.npos) continue;
    const std::string name(entry.substr(0, eq));
    if (valid_name(name)) vars.emplace_back(name, entry.substr(eq + 1));
  }
  if (vars.empty()) return false;
  out = std::move(vars);
  return true;
}

EnvList login_env_changes(const EnvList& login) {
  // These describe the shell that was run, not the user's setup.
  static const std::set<std::string> skip = {"PWD", "OLDPWD", "SHLVL", "_", "TERM", "COLUMNS", "LINES"};
  const std::vector<std::string> api = provider_variables();
  const bool have_api =
      std::any_of(api.begin(), api.end(), [](const std::string& name) { return std::getenv(name.c_str()); });
  auto is_api = [&](const std::string& name) {
    return name.starts_with("ANTHROPIC_") || name == "SERANE_PROVIDER" ||
           std::find(api.begin(), api.end(), name) != api.end();
  };
  EnvList out;
  for (const auto& [name, value] : login) {
    const char* current = std::getenv(name.c_str());
    if (name == "PATH") {
      std::string merged = merge_path(current ? current : "", value);
      if (!current || merged != current) out.emplace_back(name, std::move(merged));
    } else if (!current && !skip.count(name) && !(have_api && is_api(name))) {
      out.emplace_back(name, value);
    }
  }
  return out;
}

namespace {

// The environment a login shell ends up with, or nothing if it couldn't say.
std::optional<EnvList> shell_env(const std::string& shell, const std::string& home, const EnvList& keys,
                                 const std::string& id, bool interactive) {
  constexpr long kInteractiveMs = 5000, kLoginOnlyMs = 2000;
  // The command has the marker in two pieces, so a shell that prints its commands can't fake it.
  const std::string mark = "printf %s%s AXENV " + id;
  std::vector<std::string> argv = {shell, "-l"};
  if (interactive) argv.push_back("-i");
  argv.insert(argv.end(), {"-c", mark + "; /usr/bin/env -0; " + mark});
  // In its own session: an interactive shell would otherwise try to take over our terminal.
  const ProcResult result =
      run_process(argv, home, interactive ? kInteractiveMs : kLoginOnlyMs, nullptr, keys, {}, true);
  EnvList login;
  if (!result.spawn_error.empty() || result.dropped || !parse_env_dump(result.output, "AXENV" + id, login))
    return std::nullopt;
  return login;
}

}  // namespace

bool load_login_env() {
  const std::string home = expand_home("~");
  if (!home.starts_with('/')) return false;
  const std::string shell = user_shell();

  // Startup files may check these, for example to fetch a key only if there isn't one.
  EnvList keys;
  for (const std::string& name : provider_keys())
    if (const char* value = std::getenv(name.c_str())) keys.emplace_back(name, value);

  // Many people set PATH in the interactive startup file (.zshrc, .bashrc), but
  // that file may need a terminal, so fall back to the login files alone.
  const std::string id = std::to_string(std::random_device{}());
  std::optional<EnvList> login = shell_env(shell, home, keys, id, true);
  if (!login) login = shell_env(shell, home, keys, id, false);
  if (!login) return false;
  for (const auto& [name, value] : login_env_changes(*login)) setenv(name.c_str(), value.c_str(), 1);
  return true;
}

}  // namespace ax
