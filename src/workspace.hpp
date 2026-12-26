// What state files are in, and what changed in the workspace.
#pragma once
#include <sys/stat.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace ax {
// size is -1 when there is no regular file.
struct FileStamp {
  int64_t mtime_ns = 0, size = -1;
  uint32_t mode = 0;
  int64_t ctime_ns = 0;
  uint64_t inode = 0, device = 0;
  bool operator==(const FileStamp&) const = default;
};
FileStamp stamp_of(const std::string& abs_path);
// The stamp in a stat() or lstat() result.
FileStamp to_stamp(const struct stat& st);
// abs_path relative to cwd, or unchanged when it is outside cwd.
std::string relative_path(const std::string& cwd, const std::string& abs_path);
// A folder of installed packages, build output, caches or version control (any hidden folder too).
bool skipped_dir(const std::string& name);
// Under a folder that tools install into and nobody edits by hand, such as node_modules, .venv or .git.
bool in_dependency_dir(const std::string& path);
// SHA-256 of a regular file up to 16 MB; empty on failure or if it changes while being read.
std::string file_digest(const std::string& path);
struct Snapshot {
  std::map<std::string, FileStamp> files;  // by relative path
  bool ok = false, git = false;
  std::string problem;  // why it isn't ok
};
Snapshot take_snapshot(const std::string& cwd, const std::atomic<bool>* cancel = nullptr);
// Adds one path if it is a regular file or a symlink. Symlinks are recorded, not followed.
void add_to_snapshot(Snapshot& snap, const std::string& cwd, std::string rel);
// Files and directories a watcher saw touched (SPEC.md, F2), relative to the workspace.
struct WatchBatch {
  std::set<std::string> paths;
  bool complete = true;  // false: events may be missing, so a full snapshot is needed
};
// `base` brought up to date by checking only the touched paths, with the files that
// `git ls-files -co --exclude-standard` would list. Not ok when that can't be trusted (an incomplete batch, changed
// ignore rules or index, too many paths): take a full snapshot then.
Snapshot update_snapshot(const Snapshot& base, const std::string& cwd, const WatchBatch& touched,
                         const std::atomic<bool>* cancel = nullptr);
struct ChangeSet {
  std::vector<std::string> created, modified, deleted;
  bool empty() const { return created.empty() && modified.empty() && deleted.empty(); }
};
ChangeSet diff_snapshots(const Snapshot& before, const Snapshot& after);

}  // namespace ax
