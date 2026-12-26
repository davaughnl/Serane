// Compares workspace snapshots from before and after a call.
#include "change_observer.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

namespace fs = std::filesystem;
namespace ax {

void ChangeObserver::begin(bool reuse) {
  open_ = false;
  reused_ = reuse && reusable_;
  reusable_ = false;
}

void ChangeObserver::open(bool background, const std::atomic<bool>* cancel) {
  if (background && background_.ok) {
    pre_ = background_;
    reused_ = true;
  } else if (!reused_) {
    pre_ = current(cancel);
  }
  open_ = true;
}

// Reports each problem once, until a call is tracked again.
std::string ChangeObserver::note_problem(const std::string& problem) {
  if (problem == reported_problem_) return "";
  reported_problem_ = problem;
  if (!problem.empty()) bus_->publish({EventKind::TrackingProblem, "", problem});
  return problem;
}

void ChangeObserver::publish(const ChangeSet& changes) {
  const auto announce = [this](EventKind kind, const std::vector<std::string>& paths) {
    for (const auto& p : paths) bus_->publish({kind, (fs::path(cwd_) / p).lexically_normal().string()});
  };
  announce(EventKind::FileChanged, changes.modified);
  announce(EventKind::FileChanged, changes.created);
  announce(EventKind::FileDeleted, changes.deleted);
}

ChangeObserver::Observation ChangeObserver::close(const std::atomic<bool>* cancel) {
  Snapshot post;
  if (pre_.ok) post = current(cancel);
  std::string problem = pre_.ok ? post.problem : pre_.problem;
  if (problem.empty() && pre_.git != post.git) problem = "git's view of this folder changed while it ran";

  Observation out;
  out.reused = reused_;
  out.problem = note_problem(problem);
  if (problem.empty()) {
    out.changes = diff_snapshots(pre_, post);
    // A path can also leave the list by becoming ignored; only report it if it is gone.
    std::erase_if(out.changes.deleted, [this](const std::string& p) {
      std::error_code ec;
      return fs::symlink_status(fs::path(cwd_) / p, ec).type() != fs::file_type::not_found;
    });
    publish(out.changes);
  }
  // The end of this call is what the next one, or a later poll, is compared with.
  background_ = post;
  reusable_ = post.ok;
  if (reusable_) pre_ = std::move(post);
  open_ = false;
  return out;
}

ChangeObserver::ChangeObserver(std::string cwd, EventBus& bus)
    : cwd_(std::move(cwd)), bus_(&bus), verify_(std::getenv("SERANE_WATCH_VERIFY") != nullptr) {}

// Brings the last snapshot up to date with what the watcher saw. False if a full one is needed.
bool ChangeObserver::update_latest(const std::atomic<bool>* cancel) {
  if (!watcher_ || !latest_.ok) return false;
  Snapshot updated = update_snapshot(latest_, cwd_, watcher_->drain(true), cancel);
  if (!updated.ok) {
    ++stats_.fallbacks;
    return false;
  }
  ++stats_.incremental;
  if (verify_) updated = cross_check(std::move(updated), cancel);
  latest_ = std::move(updated);
  return true;
}

Snapshot ChangeObserver::current(const std::atomic<bool>* cancel) {
  start_watcher();  // before the first full snapshot, so nothing falls between them
  if (update_latest(cancel)) return latest_;
  // What the watcher has seen so far is covered by the full snapshot; what happens while it is taken
  // stays queued, and is only checked again next time.
  if (watcher_) watcher_->drain(false);
  ++stats_.full;
  latest_ = take_snapshot(cwd_, cancel);
  return latest_;
}

Snapshot ChangeObserver::cross_check(Snapshot updated, const std::atomic<bool>* cancel) {
  Snapshot full = take_snapshot(cwd_, cancel);
  if (!full.ok || full.files == updated.files) return updated;
  const ChangeSet cs = diff_snapshots(full, updated);
  std::string paths;
  for (const auto* list : {&cs.created, &cs.modified, &cs.deleted})
    for (const auto& p : *list) paths += " " + p;
  // Only tests set SERANE_WATCH_VERIFY: stop, so that no test can pass over a wrong report.
  std::fprintf(stderr, "serane watch mismatch:%s\n", paths.c_str());
  std::abort();
}

void ChangeObserver::start_watcher() {
  if (!watch_ || watcher_ || watcher_tried_) return;
  watcher_tried_ = true;
  watcher_ = make_watcher(cwd_);
  if (watcher_ && path_listener_) watcher_->set_listener(path_listener_);
}

bool ChangeObserver::ensure_watcher(std::string& why) {
  start_watcher();
  if (watcher_) return true;
  why = watch_ ? "there is no file watcher for this folder: that needs macOS and a git repository (a .git folder, "
                 "not a worktree) on a local disk"
               : "the file watcher is turned off (--no-watch or --no-feedback)";
  return false;
}

void ChangeObserver::set_path_listener(std::function<void(const std::string&)> listener) {
  path_listener_ = std::move(listener);
  if (watcher_) watcher_->set_listener(path_listener_);
}

void ChangeObserver::set_watch(bool on) {
  watch_ = on;
  if (!on) watcher_.reset();
  watcher_tried_ = false;
  latest_ = {};
}

void ChangeObserver::mark(const std::string& abs_path) {
  if (!background_.ok) return;
  const auto relative = fs::path(abs_path).lexically_relative(cwd_).string();
  if (!relative.empty() && !relative.starts_with("..")) background_.files[relative] = stamp_of(abs_path);
}

void ChangeObserver::clear() {
  background_ = {};
  watcher_.reset();  // started again on demand
  watcher_tried_ = false;
  latest_ = {};
  stats_ = {};
  open_ = reusable_ = reused_ = false;
  reported_problem_.clear();  // a new conversation is told again
}

}  // namespace ax
