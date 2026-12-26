// Which workspace files a call changed (SPEC.md, F2): a snapshot before, one after, and the difference,
// published as FileChanged / FileDeleted events. Back-to-back commands share a snapshot, and background
// processes are compared against the last observation, so writes between calls aren't missed.
// With a watcher (watcher.hpp), snapshots are brought up to date from the paths it saw touched, and a full
// snapshot is taken whenever it can't vouch for that.
#pragma once

#include <atomic>
#include <string>

#include <functional>
#include <memory>

#include "events.hpp"
#include "watcher.hpp"
#include "workspace.hpp"

namespace ax {

class ChangeObserver {
 public:
  ChangeObserver(std::string cwd, EventBus& bus);
  // Use a watcher when the platform and workspace allow one (default: on). It starts with the first snapshot.
  void set_watch(bool on);
  // The workspace now: brought up to date from the watcher when it can be, else a full snapshot.
  Snapshot current(const std::atomic<bool>* cancel);
  // Starts the watcher now if it can run here. False if there is none; `why` then says why.
  bool ensure_watcher(std::string& why);
  // Every change so far has reached the path listener (a no-op without a watcher).
  void sync_watcher() { if (watcher_) watcher_->sync(); }
  // Told about each path the watcher sees touched, from its thread; kept across restarts of the watcher.
  void set_path_listener(std::function<void(const std::string&)> listener);
  struct Stats { int64_t full = 0, incremental = 0, fallbacks = 0; };
  const Stats& stats() const { return stats_; }

  // Before every tool call. reuse: this call and the one before it are bash with nothing between them,
  // so the last call's closing snapshot can open this one.
  void begin(bool reuse);
  // Opens an observation for a call that may change files. background: compare against the last
  // observation instead (a process poll: background work may have changed files before it).
  void open(bool background, const std::atomic<bool>* cancel);
  bool is_open() const { return open_; }
  bool can_observe_background() const { return background_.ok; }

  struct Observation {
    ChangeSet changes;    // published as events too; deleted holds only paths that are gone
    std::string problem;  // why changes weren't tracked, when that is news to the model
    bool reused = false;  // the opening snapshot was taken before the call started
  };
  // Closes the open observation: publishes FileChanged (modified, then created) and FileDeleted.
  Observation close(const std::atomic<bool>* cancel);
  // The model's own tools changed abs_path: keep the background baseline current with it.
  void mark(const std::string& abs_path);
  void clear();

 private:
  std::string cwd_;
  EventBus* bus_;
  Snapshot pre_;                // before the current call; between calls, after the last one
  Snapshot background_;         // after the last observation, for background work
  bool open_ = false;           // pre_ was set up for the current call
  bool reusable_ = false;       // pre_ was taken after the last call
  bool reused_ = false;         // the current call reuses it
  std::string reported_problem_;  // why changes can't be tracked, as last told to the model
  // The workspace as of the watcher's last drain: what its next batch is applied to.
  Snapshot latest_;
  std::unique_ptr<Watcher> watcher_;
  std::function<void(const std::string&)> path_listener_;
  void start_watcher();
  bool watch_ = true, watcher_tried_ = false;
  bool verify_ = false;  // SERANE_WATCH_VERIFY: compare every update with a full snapshot, abort on a mismatch (tests)
  Stats stats_;
  std::string note_problem(const std::string& problem);  // returns it if it is news
  void publish(const ChangeSet& changes);
  bool update_latest(const std::atomic<bool>* cancel);
  Snapshot cross_check(Snapshot updated, const std::atomic<bool>* cancel);
};

}  // namespace ax
