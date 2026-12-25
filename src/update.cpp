#include "update.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <vector>

#include "file_io.hpp"
#include "http.hpp"
#include "installer.hpp"
#include "json.hpp"
#include "rpc.hpp"
#include "run_process.hpp"

namespace ax {

namespace fs = std::filesystem;

namespace {
constexpr std::time_t kCheckEvery = 6 * 60 * 60;
constexpr long kCheckTimeout = 10'000, kVersionTimeout = 10'000, kInstallTimeout = 15 * 60'000;
using Phase = UpdateState::Phase;

std::string env(const char* name) {
  const char* v = std::getenv(name);
  return v ? v : "";
}

std::vector<int> numbers(const std::string& version) {
  std::vector<int> out;
  const char *at = version.data(), *end = at + version.size();
  for (;;) {
    int n = 0;
    const auto [next, err] = std::from_chars(at, end, n);
    if (err != std::errc() || n < 0) return {};
    out.push_back(n);
    if (next == end) return out;
    if (*next != '.') return {};
    at = next + 1;
  }
}

// The last line a program printed, which is where these say what went wrong.
std::string last_line(std::string s) {
  s.erase(s.find_last_not_of(" \t\r\n") + 1);
  s = s.substr(s.rfind('\n') + 1);
  return s.rfind("serane: ", 0) == 0 ? s.substr(9) : s;
}

std::string find_latest(const std::atomic<bool>& cancel, std::string& error) {
  std::string body;
  HttpClient http;
  const HttpResult r = http.fetch(releases_url() + "/latest", {}, nullptr, body, cancel, kCheckTimeout);
  if (!r.error.empty()) return error = "couldn't look for a new version: " + r.error, "";
  const std::string to = r.header("location");
  const std::string version = release_version(to.substr(to.rfind('/') + 1));
  if (version.empty()) error = "couldn't look for a new version: unexpected reply (HTTP " + std::to_string(r.status) + ")";
  return version;
}

// ---- what the last check found ----

struct Found {
  std::string latest;
  std::time_t checked = 0;
};

std::string found_path() { return expand_home("~/.serane/update.json"); }

Found read_found() {
  std::string data, error;
  json::Value v;
  if (!read_all(found_path(), data, error) || !json::try_parse(data, v)) return {};
  return {release_version(v["latest"].as_str()), static_cast<std::time_t>(v["checked"].as_num())};
}

void save_found(const std::string& latest) {
  json::Value v = json::Object{};
  v.set("latest", latest);
  v.set("checked", static_cast<double>(std::time(nullptr)));
  std::string error;
  write_all(found_path(), v.dump() + "\n", error);  // if this fails, the next start checks again
}

// ---- installing ----

std::string installed_version(const Installation& to, const std::atomic<bool>& cancel) {
  const ProcResult r = run_process({to.command, "--version"}, "/", kVersionTimeout, &cancel);
  const std::string name = "serane ";
  if (r.code != 0 || r.output.rfind(name, 0) != 0) return "";
  return release_version(r.output.substr(name.size(), r.output.find('\n') - name.size()));
}

std::string install_release(const Installation& to, const std::string& version, const std::atomic<bool>& cancel) {
  if (to.kind == Installation::Kind::Homebrew) {
    // The old version stays until the next `brew cleanup`: this process still uses its helpers.
    const EnvList quiet = {{"HOMEBREW_NO_AUTO_UPDATE", "1"}, {"HOMEBREW_NO_INSTALL_CLEANUP", "1"}, {"HOMEBREW_NO_ENV_HINTS", "1"}};
    if (std::string error = run_step({to.brew, "update"}, quiet, cancel, kInstallTimeout); !error.empty()) return error;
    return run_step({to.brew, "upgrade", "serane"}, quiet, cancel, kInstallTimeout);
  }
  EnvList settings = {{"SERANE_INSTALL_VERSION", version}, {"SERANE_BIN_DIR", fs::path(to.command).parent_path().string()}};
  if (!to.home.empty()) settings.emplace_back("SERANE_INSTALL_DIR", to.home);
  return run_step({"/bin/sh", "-c", kInstaller}, settings, cancel, kInstallTimeout);
}
}  // namespace

std::string releases_url() {
  const std::string url = env("SERANE_RELEASES");
  return url.empty() ? "https://github.com/davaughnl/Serane/releases" : url;
}

std::string latest_release(const std::atomic<bool>& cancel, std::string& error) {
  return find_latest(cancel, error);
}

std::string run_step(const std::vector<std::string>& argv, const EnvList& extra, const std::atomic<bool>& cancel,
                     long timeout_ms) {
  const ProcResult r = run_process(argv, "/", timeout_ms, &cancel, extra);
  if (!r.spawn_error.empty()) return r.spawn_error;
  if (r.interrupted) return "stopped";
  if (r.timed_out) return "it took too long";
  if (r.code == 0) return "";
  const std::string line = last_line(r.output);
  return line.empty() ? argv[0] + " failed (exit status " + std::to_string(r.code) + ")" : line;
}

std::string describe(const UpdateState& s) {
  switch (s.phase) {
    case Phase::None: return "";
    case Phase::Checking: return "looking for a new version…";
    case Phase::Current: return "Serane v" SERANE_VERSION " is the latest version";
    case Phase::Available: return "Serane v" + s.version + " is available";
    case Phase::Installing: return "installing Serane v" + s.version + "…";
    case Phase::Installed: return "Serane v" + s.version + " is installed: restart serane to use it";
    case Phase::Failed: return "couldn't update: " + s.error;
  }
  return "";
}

std::string release_version(const std::string& tag) {
  const std::string version = tag.substr(!tag.empty() && tag[0] == 'v' ? 1 : 0);
  return numbers(version).empty() ? "" : version;
}

bool newer(const std::string& version, const std::string& than) {
  std::vector<int> a = numbers(version), b = numbers(than);
  if (a.empty()) return false;
  a.resize(std::max(a.size(), b.size())), b.resize(a.size());
  return a > b;
}

Installation find_installation(const std::string& exe, const std::string& path) {
  Installation out;
  std::error_code ec;
  const fs::path real = fs::canonical(exe, ec);
  if (exe.empty() || ec) return out;

  const std::string s = real.string();
  if (const size_t cellar = s.find("/Cellar/serane/"); cellar != std::string::npos) {
    const std::string bin = s.substr(0, cellar) + "/bin/";
    out = {Installation::Kind::Homebrew, bin + "serane", "", bin + "brew"};
    return out;
  }
  // install.sh's layout: <home>/<version>/bin/serane, and <home>/current.
  const fs::path version = real.parent_path().parent_path();
  if (!release_version(version.filename().string()).empty() && fs::is_symlink(version.parent_path() / "current", ec))
    out.home = version.parent_path().string();
  // The command that starts it.
  for (size_t at = 0; at <= path.size();) {
    const size_t end = std::min(path.find(':', at), path.size());
    const fs::path command = fs::path(path.substr(at, end - at)) / "serane";
    at = end + 1;
    if (!command.is_absolute() || fs::canonical(command, ec) != real || ec) continue;
    // A link to somewhere else, such as a build folder, is the user's own arrangement.
    if (out.home.empty() && fs::is_symlink(command, ec)) continue;
    out.kind = Installation::Kind::Script;
    out.command = command.string();
    return out;
  }
  return out;
}

void run_update(const Installation& to, const std::atomic<bool>& cancel, const UpdateReport& report) {
  report({Phase::Checking});
  std::string error;
  const std::string version = find_latest(cancel, error);
  if (version.empty()) return report({Phase::Failed, "", error});
  save_found(version);
  if (!newer(version, SERANE_VERSION)) return report({Phase::Current});
  if (to.kind == Installation::Kind::Other)
    return report({Phase::Failed, version,
                   "v" + version + " is out, but this serane wasn't installed in a folder on your PATH; update it the way you built it"});
  // Another session may have installed it already.
  if (installed_version(to, cancel) != version) {
    report({Phase::Installing, version});
    if (error = install_release(to, version, cancel); !error.empty()) return report({Phase::Failed, version, error});
    if (const std::string now = installed_version(to, cancel); now != version)
      return report({Phase::Failed, version, to.kind == Installation::Kind::Homebrew
                                                 ? "Homebrew doesn't have v" + version + " yet; try again later"
                                                 : to.command + " is still " + (now.empty() ? "another version" : "v" + now)});
  }
  report({Phase::Installed, version});
}

Updater::Updater(std::function<void()> changed)
    : changed_(std::move(changed)), installation_(find_installation(own_path(), env("PATH"))) {}

UpdateState Updater::state() const {
  std::lock_guard<std::mutex> g(mu_);
  return state_;
}

void Updater::set(UpdateState s) {
  {
    std::lock_guard<std::mutex> g(mu_);
    if (state_ == s) return;
    state_ = std::move(s);
  }
  if (changed_) changed_();
}

void Updater::check() {
  // Only where it can be installed: a build folder's serane is updated by building it.
  if (env("SERANE_UPDATE_CHECK") == "off" || installation_.kind == Installation::Kind::Other) return;
  const Found found = read_found();
  if (newer(found.latest, SERANE_VERSION)) set({Phase::Available, found.latest});
  const std::time_t age = std::time(nullptr) - found.checked;
  if (age >= 0 && age < kCheckEvery) return;
  work_.load([this](const std::atomic<bool>& stop) {
    std::string error;
    const std::string version = find_latest(stop, error);
    if (version.empty()) return false;  // nobody asked, so nothing is said
    save_found(version);
    if (newer(version, SERANE_VERSION)) set({Phase::Available, version});
    return true;
  });
}

void Updater::install() {
  if (state().busy()) return;
  set({Phase::Checking});
  work_.load([this](const std::atomic<bool>& stop) {
    run_update(installation_, stop, [this](const UpdateState& s) { set(s); });
    return true;
  });
}

}  // namespace ax
