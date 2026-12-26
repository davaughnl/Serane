#include "doctor.hpp"

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>

#include <curl/curl.h>

#include "chatgpt.hpp"
#include "credentials.hpp"
#include "defaults.hpp"
#include "display_path.hpp"
#include "file_io.hpp"
#include "json.hpp"
#include "mcp.hpp"
#include "permissions.hpp"
#include "provider.hpp"
#include "rpc.hpp"
#include "run_process.hpp"
#include "tools.hpp"
#include "undo_internal.hpp"
#include "update.hpp"
#include "util.hpp"

namespace ax {
namespace {

namespace fs = std::filesystem;

constexpr const char* kUpgrade = "run /update in a session, or brew upgrade serane";

std::string shown(const std::string& path) { return visible(tilde_home(path)); }

std::string joined(const std::vector<std::string>& parts, const char* separator = " · ") {
  std::string out;
  for (const std::string& part : parts) out += (out.empty() ? "" : separator) + part;
  return out;
}

std::string octal(mode_t mode) {
  char buf[8];
  std::snprintf(buf, sizeof buf, "0%o", static_cast<unsigned>(mode & 0777));
  return buf;
}

std::string gib(int64_t bytes) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.1f GB", static_cast<double>(bytes) / (int64_t{1} << 30));
  return buf;
}

DoctorCheck install_check() {
  const char* id = "install.path";
  const std::string exe = own_path(), on_path = which("serane");
  if (exe.empty()) return {id, "warn", "couldn't tell where this serane is running from", ""};
  const Installation found = find_installation(exe, env_value("PATH"));
  const std::string kind = found.kind == Installation::Kind::Homebrew ? "Homebrew"
                           : !found.home.empty() || found.kind == Installation::Kind::Script ? "script install"
                                                                                             : "build folder";  // home: install.sh's, on PATH or not
  if (on_path.empty())
    return {id, "warn", shown(exe) + " (" + kind + "), not on PATH", "add its folder to PATH, or reinstall so `serane` runs this copy"};
  std::error_code ec;
  if (fs::canonical(exe, ec) != fs::canonical(on_path, ec) || ec)
    return {id, "warn", "`serane` on PATH is " + shown(on_path) + ", but this is " + shown(exe),
            "the PATH copy shadows this one; remove or update the copy you don't use"};
  return {id, "ok", shown(on_path) + " (" + kind + ", on PATH)", ""};
}

DoctorCheck update_check(bool online) {
  if (env_value("SERANE_UPDATE_CHECK") == "off")
    return {"update", "info", "update checks are off (SERANE_UPDATE_CHECK=off); /update still works", ""};
  if (online) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    const std::atomic<bool> cancel{false};
    std::string error;
    const std::string latest = latest_release(cancel, error);
    if (latest.empty())
      return {"update", "info", "couldn't check for a new version" + (error.empty() ? "" : ": " + visible(error)), ""};
    if (newer(latest, SERANE_VERSION)) return {"update", "warn", "Serane v" + latest + " is available", kUpgrade};
    return {"update", "ok", "Serane v" SERANE_VERSION " is the latest version", ""};
  }
  // Offline: only what the last check remembered. Never claim "latest" from a cache or a failure.
  json::Value cache;
  const std::string saved = read_text_or_empty(expand_home("~/.serane/update.json"));
  const std::string latest = json::try_parse(saved, cache) ? release_version(cache["latest"].as_str()) : "";
  if (newer(latest, SERANE_VERSION))
    return {"update", "warn", "Serane v" + latest + " is available (from the last check)", kUpgrade};
  if (!latest.empty())
    return {"update", "info", "the last check found v" + latest + "; run serane doctor --online to check again", ""};
  return {"update", "info", "no update check recorded yet; run serane doctor --online to check", ""};
}

const char* connection_kind(Connection c) {
  switch (c) {
    case Connection::Browser: return "signed in";
    case Connection::Environment: return "environment";
    case Connection::SavedKey: return "saved key";
    case Connection::NotNeeded: return "no key needed";
    case Connection::None: break;
  }
  return "";
}

DoctorCheck providers_check() {
  std::vector<std::string> ready;
  for (const Provider& p : providers())
    if (const char* kind = connection_kind(connection(p)); *kind) ready.push_back(p.id + " (" + kind + ")");
  const bool exa = !env_value("EXA_API_KEY").empty() || !saved_key("EXA_API_KEY").empty();
  if (ready.empty())
    return {"providers", "fail", std::string("no provider connected") + (exa ? " (exa key present)" : ""),
            "run serane and use /login, or serane login for ChatGPT"};
  if (exa) ready.push_back("exa (key present)");
  const std::string fallback = default_provider();
  if (!fallback.empty()) {
    const Provider* p = find_provider(fallback);
    if (!p || connection(*p) == Connection::None)
      return {"providers", "warn", joined(ready) + " · default " + visible(fallback) + " is not connected",
              "connect it with /login, or choose another with /model"};
  }
  return {"providers", "ok", joined(ready), ""};
}

DoctorCheck models_check() {
  const std::string custom = env_value("SERANE_MODELS_FILE");
  const std::string path = expand_home(custom.empty() ? "~/.serane/models.json" : custom);
  if (const std::string& error = provider_config_error(); !error.empty())
    return {"config.models", "fail", visible(error), "fix " + shown(path)};
  std::error_code ec;
  return {"config.models", "ok", shown(path) + (fs::exists(path, ec) ? " parses" : " (none; built-in providers)"), ""};
}

DoctorCheck permissions_check() {
  const char* id = "config.permissions";
  const std::string dir = expand_home("~/.serane");
  struct stat st {};
  if (stat(dir.c_str(), &st) != 0) return {id, "info", shown(dir) + " not created yet", ""};
  if (access(dir.c_str(), W_OK) != 0) return {id, "fail", shown(dir) + " is not writable", "check its owner and permissions"};
  std::vector<std::string> loose;
  if ((st.st_mode & 0777) != 0700) loose.push_back(shown(dir) + " is " + octal(st.st_mode) + ", should be 0700");
  for (const char* name : {"keys.json", "chatgpt.json"}) {
    struct stat file {};
    if (stat((dir + "/" + name).c_str(), &file) == 0 && (file.st_mode & 0777) != 0600)
      loose.push_back(std::string(name) + " is " + octal(file.st_mode) + ", should be 0600");
  }
  if (!loose.empty()) return {id, "warn", joined(loose), "chmod 700 " + shown(dir) + "; chmod 600 its key files"};
  return {id, "ok", shown(dir) + " is 0700, key files 0600", ""};
}

DoctorCheck terminal_check() {
  std::string detail = "text interface";
  if (!isatty(STDOUT_FILENO)) detail += " · output is not a terminal";
  else if (!env_value("NO_COLOR").empty()) detail += " · NO_COLOR set";
  return {"terminal", "info", detail, ""};
}

DoctorCheck git_check(const std::string& cwd) {
  const std::string git = which("git");
  if (git.empty()) return {"git", "fail", "git not found on PATH", "install git: undo snapshots and change tracking need it"};
  const ProcResult run = run_process({git, "--version"}, cwd, 5000);
  const std::string version = run.output.substr(0, run.output.find('\n'));
  if (run.code != 0 || version.empty()) return {"git", "fail", shown(git) + " doesn't run", "check the git installation"};
  const ProcResult repo = run_process({git, "rev-parse", "--is-inside-work-tree"}, cwd, 5000);
  const bool inside = repo.code == 0 && repo.output.rfind("true", 0) == 0;
  return {"git", "ok", visible(version) + (inside ? " · this folder is a repository" : " · this folder is not a repository"), ""};
}

DoctorCheck undo_disk_check() {
  std::string dir = expand_home("~/.serane");
  struct statvfs disk {};
  while (statvfs(dir.c_str(), &disk) != 0) {  // ~/.serane may not exist yet: ask its parent
    const std::string parent = fs::path(dir).parent_path().string();
    if (parent.empty() || parent == dir) return {"undo.disk", "info", "couldn't tell free disk space", ""};
    dir = parent;
  }
  const int64_t free = static_cast<int64_t>(disk.f_bavail) * static_cast<int64_t>(disk.f_frsize);
  if (free >= 2 * undo_detail::kMinFree) return {"undo.disk", "ok", gib(free) + " free (needs at least 1 GB)", ""};
  const bool low = free < undo_detail::kMinFree;
  return {"undo.disk", low ? "fail" : "warn", gib(free) + " free (undo needs at least 1 GB)",
          low ? "free up disk space, or run with --no-undo" : ""};
}

DoctorCheck mcp_check(const std::string& cwd) {
  std::vector<std::string> warnings, names, untrusted;
  const auto files = load_mcp_config(cwd, warnings);  // parses only; nothing is started
  if (!warnings.empty()) {
    for (std::string& w : warnings) w = visible(w);
    return {"mcp.config", "fail", joined(warnings), "fix the MCP config file named above"};
  }
  for (const auto& f : files) {
    for (const auto& s : f.servers) names.push_back(visible(s.name));
    if (f.project && !f.servers.empty() && server_changes(cwd, f.servers)) untrusted.push_back(shown(f.path));
  }
  if (names.empty()) return {"mcp.config", "info", "no MCP servers configured", ""};
  if (!untrusted.empty())
    return {"mcp.config", "warn", joined(names, ", ") + " · " + untrusted.front() + " is not trusted",
            "its servers won't run until you trust this folder"};
  return {"mcp.config", "ok", joined(names, ", "), ""};
}

long count(const std::vector<DoctorCheck>& checks, const char* status) {
  return std::count_if(checks.begin(), checks.end(), [&](const DoctorCheck& c) { return c.status == status; });
}

void print_report(const std::vector<DoctorCheck>& checks) {
  const bool color = isatty(STDOUT_FILENO) && env_value("NO_COLOR").empty();
  const auto paint = [&](const char* code, const std::string& s) { return color ? code + s + "\x1b[0m" : s; };
  std::printf("%s\n", paint("\x1b[1m", "Serane doctor · " SERANE_VERSION).c_str());
  if (color) std::printf("%s\n", paint("\x1b[38;5;30m", "────────────────────────────────────────").c_str());
  size_t widest = 0;
  for (const auto& c : checks) widest = std::max(widest, c.id.size());
  for (const auto& c : checks) {
    const char *mark = "·", *code = "\x1b[2m";
    if (c.status == "ok") mark = "✓", code = "\x1b[38;5;28m";
    else if (c.status == "warn") mark = "!", code = "\x1b[38;5;130m";
    else if (c.status == "fail") mark = "✗", code = "\x1b[31m";
    std::printf(" %s %-*s %s\n", paint(code, mark).c_str(), static_cast<int>(widest), c.id.c_str(), c.detail.c_str());
    if (!c.hint.empty()) std::printf("     %s\n", paint("\x1b[2m", "→ " + c.hint).c_str());
  }
  std::printf("\n%ld ok · %ld warnings · %ld failures\n", count(checks, "ok"), count(checks, "warn"), count(checks, "fail"));
}

}  // namespace

std::vector<DoctorCheck> doctor_checks(const DoctorOptions& options) {
  std::error_code ec;
  const std::string cwd = fs::current_path(ec).string();
  return {install_check(),
          {"version", "info", "Serane " SERANE_VERSION, ""},
          update_check(options.online),
          providers_check(),
          models_check(),
          permissions_check(),
          terminal_check(),
          git_check(cwd),
          undo_disk_check(),
          mcp_check(cwd)};
}

int doctor_exit_code(const std::vector<DoctorCheck>& checks, bool strict) {
  return count(checks, "fail") || (strict && count(checks, "warn")) ? 1 : 0;
}

std::string doctor_json(const std::vector<DoctorCheck>& checks) {
  json::Value summary = json::Object{};
  for (const char* status : {"ok", "warn", "fail", "info"}) summary.set(status, static_cast<double>(count(checks, status)));
  json::Value list = json::Array{};
  for (const auto& c : checks) {
    json::Value item = json::Object{{"id", c.id}, {"status", c.status}, {"detail", c.detail}};
    if (!c.hint.empty()) item.set("hint", c.hint);
    list.push(std::move(item));
  }
  json::Value out = json::Object{{"version", SERANE_VERSION}};
  out.set("ok", doctor_exit_code(checks, false) == 0);
  out.set("summary", std::move(summary));
  out.set("checks", std::move(list));
  return out.dump() + "\n";
}

int run_doctor(const std::vector<std::string>& args) {
  DoctorOptions options;
  for (const auto& a : args) {
    if (a == "-h" || a == "--help") {
      std::puts("usage: serane doctor [--json] [--online] [--strict]\n\n"
                "Check the install, providers, config and terminal (read-only, offline by default).\n"
                "  --json    Print the report as JSON.\n"
                "  --online  Also check provider connectivity.\n"
                "  --strict  Return a nonzero status for warnings as well as errors.");
      return 0;
    }
    if (a == "--json") options.json = true;
    else if (a == "--online") options.online = true;
    else if (a == "--strict") options.strict = true;
    else {
      std::fprintf(stderr, "serane: doctor doesn't take %s. Use: serane doctor [--json] [--online] [--strict]. "
                           "To send a prompt that starts with it, use: serane -- doctor ...\n",
                   visible(a).c_str());
      return 2;
    }
  }
  const auto checks = doctor_checks(options);
  if (options.json) std::fputs(doctor_json(checks).c_str(), stdout);
  else print_report(checks);
  return doctor_exit_code(checks, options.strict);
}

}  // namespace ax
