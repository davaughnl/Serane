// Cheap workspace identity and bounded content verification for files the model reads.
#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace ax {
struct FileStamp {
  int64_t mtime_ns = 0, size = -1;
  uint32_t mode = 0;
  int64_t ctime_ns = 0;
  uint64_t inode = 0, device = 0;
  bool operator==(const FileStamp&) const = default;
};
FileStamp stamp_of(const std::string& abs_path);
// abs_path relative to cwd, or abs_path itself when it is outside cwd.
std::string relative_path(const std::string& cwd, const std::string& abs_path);
// Whether a path is inside a folder of installed packages, caches or version control (node_modules,
// .venv, __pycache__, .git and the like), which tools install and nobody edits by hand.
bool skipped_dir(const std::string& name);
bool in_dependency_dir(const std::string& path);
// SHA-256 of a regular file up to 16 MB; empty on failure or a concurrent change.
std::string file_digest(const std::string& path);

struct Snapshot {
  std::map<std::string, FileStamp> files;
  bool ok = false, git = false;
  std::string problem;
};
Snapshot take_snapshot(const std::string& cwd, const std::atomic<bool>* cancel = nullptr);
// Adds one path to a snapshot, if it is a regular file or a symlink. Symlinks are recorded, not followed.
void add_to_snapshot(Snapshot& snap, const std::string& cwd, std::string rel);

// Paths a watcher saw touched (SPEC.md, F2), relative to the workspace: files or directories.
struct WatchBatch {
  std::set<std::string> paths;
  bool complete = true;  // false: events may be missing, so a full snapshot is needed
};
// base brought up to date by checking only the touched paths, answering what
// `git ls-files -co --exclude-standard` would for them. ok is false when that can't be trusted (an
// incomplete batch, changed ignore rules or index, too many paths): take a full snapshot then.
Snapshot update_snapshot(const Snapshot& base, const std::string& cwd, const WatchBatch& touched,
                         const std::atomic<bool>* cancel = nullptr);
struct ChangeSet {
  std::vector<std::string> created, modified, deleted;
  bool empty() const { return created.empty() && modified.empty() && deleted.empty(); }
};
ChangeSet diff_snapshots(const Snapshot& before, const Snapshot& after);
}
