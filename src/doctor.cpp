#include "doctor.hpp"

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <curl/curl.h>

#include "chatgpt.hpp"
#include "credentials.hpp"
#include "defaults.hpp"
#include "display_path.hpp"
#include "json.hpp"
#include "mcp.hpp"
#include "pixel_terminal.hpp"
#include "provider.hpp"
#include "rpc.hpp"
#include "run_process.hpp"
#include "tools.hpp"
#include "undo_internal.hpp"
#include "update.hpp"

namespace ax {
namespace {

namespace fs = std::filesystem;

std::string env(const char* name) {
  const char* v = std::getenv(name);
  return v ? v : "";
}

std::string shown(const std::string& path) { return visible(tilde_home(path)); }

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
  const std::string exe = own_path();
  const std::string on_path = which("serane");
  const Installation inst = find_installation(exe, env("PATH"));
  const std::string kind = inst.kind == Installation::Kind::Homebrew ? "Homebrew"
                           : inst.kind == Installation::Kind::Script ? "script install"
                                                                      : "build folder";
  if (exe.empty()) return {"install.path", "warn", "couldn't tell where this serane is running from", ""};
  if (on_path.empty())
    return {"install.path", "warn", shown(exe) + " (" + kind + "), not on PATH",
            "add its folder to PATH, or reinstall so `serane` runs this copy"};
  std::error_code ec;
  const fs::path real_exe = fs::canonical(exe, ec), real_path = fs::canonical(on_path, ec);
  if (ec || real_exe != real_path)
    return {"install.path", "warn",
            "`serane` on PATH is " + shown(on_path) + ", but this is " + shown(exe),
            "the PATH copy shadows this one; remove or update the copy you don't use"};
  return {"install.path", "ok", shown(on_path) + " (" + kind + ", on PATH)", ""};
}

DoctorCheck update_check(bool online) {
  if (env("SERANE_UPDATE_CHECK") == "off")
    return {"update", "info", "update checks are off (SERANE_UPDATE_CHECK=off); /update still works", ""};
  if (online) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    std::atomic<bool> cancel{false};
    std::string error;
    const std::string latest = latest_release(cancel, error);
    if (latest.empty())
      return {"update", "info", "couldn't check for a new version" + (error.empty() ? "" : ": " + visible(error)), ""};
    if (newer(latest, SERANE_VERSION))
      return {"update", "warn", "Serane v" + latest + " is available", "run /update in a session, or brew upgrade serane"};
    return {"update", "ok", "Serane v" SERANE_VERSION " is the latest version", ""};
  }
  // Offline: only what the last check remembered. Never claim "latest" from a cache or a failure.
  std::ifstream in(expand_home("~/.serane/update.json"));
  std::stringstream ss;
  ss << in.rdbuf();
  json::Value v;
  const std::string latest = json::try_parse(ss.str(), v) ? release_version(v["latest"].as_str()) : "";
  if (newer(latest, SERANE_VERSION))
    return {"update", "warn", "Serane v" + latest + " is available (from the last check)",
            "run /update in a session, or brew upgrade serane"};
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
    case Connection::None: return "";
  }
  return "";
}

DoctorCheck providers_check() {
  std::vector<std::string> ready;
  for (const Provider& p : providers())
    if (const char* kind = connection_kind(connection(p)); *kind) ready.push_back(p.id + " (" + kind + ")");
  const bool exa = !env("EXA_API_KEY").empty() || !saved_key("EXA_API_KEY").empty();
  std::string detail;
  for (const auto& r : ready) detail += (detail.empty() ? "" : " · ") + r;
  if (exa) detail += (detail.empty() ? "" : " · ") + std::string("exa (key present)");
  if (ready.empty())
    return {"providers", "fail", std::string("no provider connected") + (exa ? " (exa key present)" : ""),
            "run serane and use /login, or serane login for ChatGPT"};
  const std::string def = default_provider();
  if (!def.empty()) {
    const Provider* p = find_provider(def);
    if (!p || connection(*p) == Connection::None)
      return {"providers", "warn", detail + " · default " + visible(def) + " is not connected",
              "connect it with /login, or choose another with /model"};
  }
  return {"providers", "ok", detail, ""};
}

DoctorCheck models_check() {
  const std::string path = env("SERANE_MODELS_FILE").empty() ? expand_home("~/.serane/models.json")
                                                              : expand_home(env("SERANE_MODELS_FILE"));
  if (const std::string& error = provider_config_error(); !error.empty())
    return {"config.models", "fail", visible(error), "fix " + shown(path)};
  std::error_code ec;
  return {"config.models", "ok",
          shown(path) + (fs::exists(path, ec) ? " parses" : " (none; built-in providers)"), ""};
}

DoctorCheck permissions_check() {
  const std::string dir = expand_home("~/.serane");
  struct stat st {};
  if (stat(dir.c_str(), &st) != 0)
    return {"config.permissions", "info", shown(dir) + " not created yet", ""};
  if (access(dir.c_str(), W_OK) != 0)
    return {"config.permissions", "fail", shown(dir) + " is not writable", "check its owner and permissions"};
  std::vector<std::string> loose;
  if ((st.st_mode & 0777) != 0700) loose.push_back(shown(dir) + " is " + octal(st.st_mode) + ", should be 0700");
  for (const char* name : {"keys.json", "chatgpt.json"}) {
    struct stat fst {};
    if (stat((dir + "/" + name).c_str(), &fst) == 0 && (fst.st_mode & 0777) != 0600)
      loose.push_back(std::string(name) + " is " + octal(fst.st_mode) + ", should be 0600");
  }
  if (!loose.empty()) {
    std::string detail;
    for (const auto& l : loose) detail += (detail.empty() ? "" : " · ") + l;
    return {"config.permissions", "warn", detail, "chmod 700 " + shown(dir) + "; chmod 600 its key files"};
  }
  return {"config.permissions", "ok", shown(dir) + " is 0700, key files 0600", ""};
}

DoctorCheck terminal_check() {
  const PixelTerminal pixel = pixel_terminal();
  std::string detail = pixel.detail;
  if (!isatty(STDOUT_FILENO)) detail += " · output is not a terminal";
  else if (!env("NO_COLOR").empty()) detail += " · NO_COLOR set";
  return {"terminal.pixel", "info", detail, ""};
}

DoctorCheck git_check(const std::string& cwd) {
  const std::string git = which("git");
  if (git.empty())
    return {"git", "fail", "git not found on PATH", "install git: undo snapshots and change tracking need it"};
  const ProcResult r = run_process({git, "--version"}, cwd, 5000);
  std::string version = r.output.substr(0, r.output.find('\n'));
  if (r.code != 0 || version.empty())
    return {"git", "fail", shown(git) + " doesn't run", "check the git installation"};
  const ProcResult repo = run_process({git, "rev-parse", "--is-inside-work-tree"}, cwd, 5000);
  const bool in_repo = repo.code == 0 && repo.output.rfind("true", 0) == 0;
  return {"git", "ok", visible(version) + (in_repo ? " · this folder is a repository" : " · this folder is not a repository"), ""};
}

DoctorCheck undo_disk_check() {
  std::string dir = expand_home("~/.serane");
  struct statvfs vfs {};
  while (statvfs(dir.c_str(), &vfs) != 0) {  // ~/.serane may not exist yet: ask its parent
    const fs::path parent = fs::path(dir).parent_path();
    if (parent.empty() || parent.string() == dir) return {"undo.disk", "info", "couldn't tell free disk space", ""};
    dir = parent.string();
  }
  const int64_t free_bytes = static_cast<int64_t>(vfs.f_bavail) * static_cast<int64_t>(vfs.f_frsize);
  if (free_bytes < undo_detail::kMinFree)
    return {"undo.disk", "fail", gib(free_bytes) + " free (undo needs at least 1 GB)",
            "free up disk space, or run with --no-undo"};
  if (free_bytes < 2 * undo_detail::kMinFree)
    return {"undo.disk", "warn", gib(free_bytes) + " free (undo needs at least 1 GB)", ""};
  return {"undo.disk", "ok", gib(free_bytes) + " free (needs at least 1 GB)", ""};
}

DoctorCheck mcp_check(const std::string& cwd) {
  std::vector<std::string> warnings;
  const auto files = load_mcp_config(cwd, warnings);  // parses only; nothing is started
  if (!warnings.empty()) {
    std::string detail;
    for (const auto& w : warnings) detail += (detail.empty() ? "" : " · ") + visible(w);
    return {"mcp.config", "fail", detail, "fix the MCP config file named above"};
  }
  std::vector<std::string> names, untrusted;
  for (const auto& f : files) {
    for (const auto& s : f.servers) names.push_back(s.name);
    if (f.project && !f.servers.empty() && !project_trusted(cwd)) untrusted.push_back(shown(f.path));
  }
  if (names.empty()) return {"mcp.config", "info", "no MCP servers configured", ""};
  std::string detail;
  for (const auto& n : names) detail += (detail.empty() ? "" : ", ") + visible(n);
  if (!untrusted.empty())
    return {"mcp.config", "warn", detail + " · " + untrusted.front() + " is not trusted",
            "its servers won't run until you trust this folder"};
  return {"mcp.config", "ok", detail, ""};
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
  for (const auto& c : checks)
    if (c.status == "fail" || (strict && c.status == "warn")) return 1;
  return 0;
}

std::string doctor_json(const std::vector<DoctorCheck>& checks) {
  json::Value summary = json::Object{};
  for (const char* s : {"ok", "warn", "fail", "info"})
    summary.set(s, static_cast<double>(std::count_if(checks.begin(), checks.end(),
                                                     [&](const DoctorCheck& c) { return c.status == s; })));
  json::Value list = json::Array{};
  for (const auto& c : checks) {
    json::Value item = json::Object{};
    item.set("id", c.id);
    item.set("status", c.status);
    item.set("detail", c.detail);
    if (!c.hint.empty()) item.set("hint", c.hint);
    list.push(std::move(item));
  }
  json::Value out = json::Object{};
  out.set("version", SERANE_VERSION);
  out.set("ok", doctor_exit_code(checks, false) == 0);
  out.set("summary", std::move(summary));
  out.set("checks", std::move(list));
  return out.dump() + "\n";
}

int run_doctor(const std::vector<std::string>& args) {
  DoctorOptions options;
  for (const auto& a : args) {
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
  if (options.json) {
    std::fputs(doctor_json(checks).c_str(), stdout);
    return doctor_exit_code(checks, options.strict);
  }
  const bool color = isatty(STDOUT_FILENO) && env("NO_COLOR").empty();
  auto paint = [&](const char* code, const std::string& s) {
    return color ? std::string(code) + s + "\x1b[0m" : s;
  };
  std::printf("%s\n", paint("\x1b[1m", "Serane doctor · " SERANE_VERSION).c_str());
  if (color) std::printf("%s\n", paint("\x1b[36m", "────────────────────────────────────────").c_str());
  size_t widest = 0;
  for (const auto& c : checks) widest = std::max(widest, c.id.size());
  int ok = 0, warn = 0, fail = 0;
  for (const auto& c : checks) {
    const char* mark = c.status == "ok" ? "✓" : c.status == "warn" ? "!" : c.status == "fail" ? "✗" : "·";
    const char* code = c.status == "ok" ? "\x1b[32m" : c.status == "warn" ? "\x1b[33m" : c.status == "fail" ? "\x1b[31m" : "\x1b[2m";
    ok += c.status == "ok";
    warn += c.status == "warn";
    fail += c.status == "fail";
    std::printf(" %s %-*s %s\n", paint(code, mark).c_str(), static_cast<int>(widest), c.id.c_str(), c.detail.c_str());
    if (!c.hint.empty()) std::printf("     %s\n", paint("\x1b[2m", "→ " + c.hint).c_str());
  }
  std::printf("\n%d ok · %d warnings · %d failures\n", ok, warn, fail);
  return doctor_exit_code(checks, options.strict);
}

}  // namespace ax
