// A native file watcher for the workspace (SPEC.md, F2): which paths were touched since the last drain,
// so a snapshot can be brought up to date by checking only those (update_snapshot in workspace.hpp).
// It only says what to look at; snapshots stay the ground truth, and a batch that may be missing
// events says so, so the caller takes a full snapshot.
#pragma once

#include <functional>
#include <memory>
#include <string>

#include "workspace.hpp"

namespace ax {

class Watcher {
 public:
  virtual ~Watcher() = default;
  // Everything touched since the last drain. barrier: first wait until every change made before this call
  // has been delivered; if that can't be confirmed in time, the batch is marked incomplete.
  virtual WatchBatch drain(bool barrier) = 0;
  // Also told about each touched path as it arrives, from the watcher's own thread (for wakes).
  // Paths inside .git/ aren't passed on.
  virtual void set_listener(std::function<void(const std::string&)> listener) = 0;
  // Waits until every change made before this call has reached the listener, without draining. False if that
  // couldn't be confirmed in time.
  virtual bool sync() = 0;
};

// A watcher for cwd, or nullptr when none can vouch for it: no backend for this platform, not a plain git
// repository (no .git folder, or a .git file as in a worktree), not a local volume, or it failed to start.
std::unique_ptr<Watcher> make_watcher(const std::string& cwd);

}  // namespace ax
