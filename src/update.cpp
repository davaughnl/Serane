#include "update.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

#include "file_io.hpp"
#include "http.hpp"
#include "installer.hpp"
#include "json.hpp"
#include "rpc.hpp"
#include "run_process.hpp"
#include "util.hpp"

namespace ax {

namespace fs = std::filesystem;

namespace {
constexpr std::time_t kCheckEvery = 6 * 60 * 60;
constexpr long kCheckTimeout = 10'000, kVersionTimeout = 10'000, kInstallTimeout = 15 * 60'000;
using Phase = UpdateState::Phase;

// The parts of a dot-separated number; none if `version` is anything else.
std::vector<int> numbers(std::string_view version) {
  std::vector<int> out;
  while (true) {
    const size_t dot = version.find('.');
    const std::string_view part = version.substr(0, dot);
    int n = 0;
    const auto [end, err] = std::from_chars(part.data(), part.data() + part.size(), n);
    if (err != std::errc() || end != part.data() + part.size() || n < 0) return {};
    out.push_back(n);
    if (dot == std::string_view::npos) return out;
    version.remove_prefix(dot + 1);
  }
}

// A program's last line of output, where these say what went wrong.
std::string last_line(std::string s) {
  s.erase(s.find_last_not_of(" \t\r\n") + 1);
  s = s.substr(s.rfind('\n') + 1);
  constexpr std::string_view ours = "serane: ";  // install.sh starts its messages with this
  return s.starts_with(ours) ? s.substr(ours.size()) : s;
}

// What the last check found.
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

// The version the installed command reports, or "".
std::string installed_version(const Installation& to, const std::atomic<bool>& cancel) {
  const ProcResult r = run_process({to.command, "--version"}, "/", kVersionTimeout, &cancel);
  constexpr std::string_view name = "serane ";
  if (r.code != 0 || !r.output.starts_with(name)) return "";
  return release_version(r.output.substr(name.size(), r.output.find('\n') - name.size()));
}

std::string brew_upgrade(const std::string& brew, const std::atomic<bool>& cancel) {
  // No cleanup: this process still uses the old version's helpers.
  const EnvList quiet = {{"HOMEBREW_NO_AUTO_UPDATE", "1"}, {"HOMEBREW_NO_INSTALL_CLEANUP", "1"}, {"HOMEBREW_NO_ENV_HINTS", "1"}};
  std::string error = run_step({brew, "update"}, quiet, cancel, kInstallTimeout);
  if (error.empty()) error = run_step({brew, "upgrade", "serane"}, quiet, cancel, kInstallTimeout);
  return error;
}

std::string run_installer(const Installation& to, const std::string& version, const std::atomic<bool>& cancel) {
  EnvList settings = {{"SERANE_INSTALL_VERSION", version}, {"SERANE_BIN_DIR", fs::path(to.command).parent_path().string()}};
  if (!to.home.empty()) settings.emplace_back("SERANE_INSTALL_DIR", to.home);
  return run_step({"/bin/sh", "-c", kInstaller}, settings, cancel, kInstallTimeout);
}

// Why the command isn't at `version` after installing it, or "".
std::string check_installed(const Installation& to, const std::string& version, const std::atomic<bool>& cancel) {
  const std::string now = installed_version(to, cancel);
  if (now == version) return "";
  if (to.kind == Installation::Kind::Homebrew) return "Homebrew doesn't have v" + version + " yet; try again later";
  return to.command + " is still " + (now.empty() ? "another version" : "v" + now);
}

// Brings the installed serane to `version`, unless another session already has. Why it didn't, or "".
std::string upgrade(const Installation& to, const std::string& version, const std::atomic<bool>& cancel,
                    const UpdateReport& report) {
  if (installed_version(to, cancel) == version) return "";
  report({Phase::Installing, version});
  std::string error = to.kind == Installation::Kind::Homebrew ? brew_upgrade(to.brew, cancel)
                                                              : run_installer(to, version, cancel);
  return error.empty() ? check_installed(to, version, cancel) : error;
}

std::optional<Installation> homebrew_installation(const std::string& real) {
  const size_t cellar = real.find("/Cellar/serane/");
  if (cellar == std::string::npos) return std::nullopt;
  const std::string bin = real.substr(0, cellar) + "/bin/";
  return Installation{Installation::Kind::Homebrew, bin + "serane", "", bin + "brew"};
}

// install.sh's layout is <home>/<version>/bin/serane, and <home>/current. Its <home>, or "".
std::string installer_home(const fs::path& real) {
  const fs::path version = real.parent_path().parent_path();
  std::error_code ec;
  if (release_version(version.filename().string()).empty() || !fs::is_symlink(version.parent_path() / "current", ec))
    return "";
  return version.parent_path().string();
}

// Which command on PATH starts `real`, or "". A link to somewhere else, such as a build folder, is the
// user's own arrangement, so without an install.sh home a link doesn't count.
std::string command_on_path(const fs::path& real, const std::string& path, bool links_count) {
  std::error_code ec;
  const auto starts_it = [&](const fs::path& command) {
    if (!command.is_absolute() || fs::canonical(command, ec) != real || ec) return false;
    return links_count || !fs::is_symlink(command, ec);
  };
  for (size_t at = 0; at <= path.size();) {
    const size_t end = std::min(path.find(':', at), path.size());
    const fs::path command = fs::path(path.substr(at, end - at)) / "serane";
    if (starts_it(command)) return command.string();
    at = end + 1;
  }
  return "";
}

// Looks for the latest release and keeps what it finds. "" with `error` set if it can't.
std::string look_up(const std::atomic<bool>& cancel, std::string& error) {
  const std::string version = latest_release(cancel, error);
  if (!version.empty()) save_found(version);
  return version;
}
}  // namespace

std::string releases_url() {
  const std::string url = env_value("SERANE_RELEASES");
  return url.empty() ? "https://github.com/davaughnl/Serane/releases" : url;
}

std::string latest_release(const std::atomic<bool>& cancel, std::string& error) {
  std::string body;
  HttpClient http;
  const HttpResult r = http.fetch(releases_url() + "/latest", {}, nullptr, body, cancel, kCheckTimeout);
  if (!r.error.empty()) return error = "couldn't look for a new version: " + r.error, "";
  const std::string to = r.header("location");
  const std::string version = release_version(to.substr(to.rfind('/') + 1));
  if (version.empty()) error = "couldn't look for a new version: unexpected reply (HTTP " + std::to_string(r.status) + ")";
  return version;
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
  if (const auto brewed = homebrew_installation(real.string())) return *brewed;
  out.home = installer_home(real);
  out.command = command_on_path(real, path, !out.home.empty());
  if (!out.command.empty()) out.kind = Installation::Kind::Script;
  return out;
}

void run_update(const Installation& to, const std::atomic<bool>& cancel, const UpdateReport& report) {
  report({Phase::Checking});
  std::string error;
  const std::string version = look_up(cancel, error);
  const auto failed = [&](const std::string& why) { report({Phase::Failed, version, why}); };
  if (version.empty()) return failed(error);
  if (!newer(version, SERANE_VERSION)) return report({Phase::Current});
  if (to.kind == Installation::Kind::Other)
    return failed("v" + version +
                  " is out, but this serane wasn't installed in a folder on your PATH; update it the way you built it");
  if (error = upgrade(to, version, cancel, report); !error.empty()) return failed(error);
  report({Phase::Installed, version});
}

Updater::Updater(std::function<void()> changed)
    : changed_(std::move(changed)), installation_(find_installation(own_path(), env_value("PATH"))) {}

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

// Says so if `version` is one to update to.
void Updater::offer(const std::string& version) {
  if (newer(version, SERANE_VERSION)) set({Phase::Available, version});
}

void Updater::check() {
  // Only where it can be installed: a build folder's serane is updated by building it.
  if (env_value("SERANE_UPDATE_CHECK") == "off" || installation_.kind == Installation::Kind::Other) return;
  const Found found = read_found();
  offer(found.latest);
  const std::time_t age = std::time(nullptr) - found.checked;
  if (age >= 0 && age < kCheckEvery) return;
  work_.load([this](const std::atomic<bool>& stop) {
    std::string error;  // nobody asked, so nothing is said
    const std::string version = look_up(stop, error);
    offer(version);
    return !version.empty();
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
