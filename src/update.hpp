// Finds newer releases and installs them the way this serane was installed. The check follows where
// <releases>/latest redirects, at most every few hours, and is cached in ~/.serane/update.json.
// SERANE_UPDATE_CHECK=off stops the check; /update still works.
#pragma once

#include <atomic>
#include <ctime>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "loader.hpp"
#include "rpc.hpp"

namespace ax {

struct UpdateState {
  enum class Phase {
    None,        // nothing to say
    Checking,    // because the user asked
    Current,     // the user asked, and this is the latest
    Available,
    Installing,
    Installed,   // for the next start: this process is still the old version
    Failed,
  };
  Phase phase = Phase::None;
  std::string version;  // the release it's about, such as "0.2.4"
  std::string error;    // why it failed

  bool busy() const { return phase == Phase::Checking || phase == Phase::Installing; }
  bool operator==(const UpdateState&) const = default;
};

// What a state says to the user, in one line.
std::string describe(const UpdateState& s);

// "v1.0.0" or "1.0.0" as "1.0.0"; "" for anything that isn't dot-separated numbers.
std::string release_version(const std::string& tag);
bool newer(const std::string& version, const std::string& than);

// How the running program was installed, which decides how it's updated.
struct Installation {
  enum class Kind {
    Script,    // install.sh, or a copy in a folder on PATH, which install.sh replaces with its link
    Homebrew,
    Other,     // such as a build folder: left alone
  };
  Kind kind = Kind::Other;
  std::string command;   // what the user runs, such as ~/.local/bin/serane
  std::string home;      // Script: where the versions are, or "" for install.sh's default
  std::string brew;      // Homebrew: the brew program
};
// `exe`: the running program. `path`: the value of $PATH.
Installation find_installation(const std::string& exe, const std::string& path);

// Installs the latest release, looking for it first. Reports each state it goes through, the last one included.
using UpdateReport = std::function<void(const UpdateState&)>;
void run_update(const Installation& to, const std::atomic<bool>& cancel, const UpdateReport& report);

// Where releases are: SERANE_RELEASES, or this repository's on GitHub.
std::string releases_url();
// The latest release's version, asked now. "" with `error` set if it couldn't be told.
std::string latest_release(const std::atomic<bool>& cancel, std::string& error);
// Runs a program that installs something. Why it failed, or "".
std::string run_step(const std::vector<std::string>& argv, const EnvList& extra, const std::atomic<bool>& cancel, long timeout_ms);

// The same in the background, and the check at startup. Thread-safe.
class Updater {
 public:
  // `changed` is called on any thread when state() changes.
  explicit Updater(std::function<void()> changed = {});

  void check();    // unless it's turned off. What was found last time is known at once
  void install();
  UpdateState state() const;

 private:
  void set(UpdateState s);
  void offer(const std::string& version);

  std::function<void()> changed_;
  Installation installation_;
  mutable std::mutex mu_;
  UpdateState state_;
  Loader<bool> work_;  // last, so it stops before what it uses goes
};

}  // namespace ax
