// The feedback layer: notes ax appends to tool results so the model learns
// what happened without spending turns finding out (SPEC.md, F1-F3).
//   F1  after write_file / edit_file: a parse-only syntax check of that file
//   F2  around mutating bash calls: which workspace files were created, modified, deleted
//   F2b files the model read that changed outside its tools
//   F3  a command that fails again with identical output and no detected file changes
// Notes are only ever appended to the current result, so history stays byte-stable.
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "json.hpp"
#include "tools.hpp"

namespace ax {

struct FileStamp {
  int64_t mtime_ns = 0;
  int64_t size = -1;  // -1: missing
  uint32_t mode = 0;  // type and permissions
  bool operator==(const FileStamp& o) const {
    return mtime_ns == o.mtime_ns && size == o.size && mode == o.mode;
  }
  bool operator!=(const FileStamp& o) const { return !(*this == o); }
};

FileStamp stamp_of(const std::string& abs_path);

// Relative path -> stamp for the files that matter in a workspace: tracked and
// untracked-but-not-ignored files in git, else a bounded walk that skips
// hidden and build/dependency directories. `ok` is false when the workspace is
// too large to snapshot cheaply.
struct Snapshot {
  std::map<std::string, FileStamp> files;
  bool ok = false;
  bool git = false;       // listed by git; otherwise by the bounded walk
  bool complete = false;  // false when it contains something we can't compare (submodule, nested repo)
};
Snapshot take_snapshot(const std::string& cwd);

struct ChangeSet {
  std::vector<std::string> created, modified, deleted;
  bool empty() const { return created.empty() && modified.empty() && deleted.empty(); }
};
ChangeSet diff_snapshots(const Snapshot& before, const Snapshot& after);

// F1: parse-only check of one file. Returns "" when there is nothing to say
// (no checker for this type, toolchain missing); otherwise a short note.
std::string check_file(const std::string& abs_path, const std::string& cwd, const std::atomic<bool>* cancel);

// The flags of a compile_commands.json command line that are on an exact
// allowlist (include paths, defines, language standard, a few dialect flags).
// Everything else is dropped, as are @file values: compilers expand those first.
std::vector<std::string> safe_compile_flags(const std::vector<std::string>& args);

class Feedback {
 public:
  explicit Feedback(std::string cwd = "") : cwd_(std::move(cwd)) {}

  // Call around every built-in tool execution.
  void before(const std::string& name, const json::Value& input);
  void after(const std::string& name, const json::Value& input, ToolResult& result,
             const std::atomic<bool>* cancel);

  void clear();  // forget reads and failures (new conversation)

 private:
  std::string rel(const std::string& abs) const;
  std::vector<std::string> stale_reads();  // marks them reported

  std::string cwd_;
  struct Read {
    FileStamp stamp;
    bool stale = false;  // changed since read, already reported
  };
  std::map<std::string, Read> reads_;  // abs path -> stamp when last read or written by the model
  struct Failure {
    bool comparable;       // a complete snapshot was taken after the failure
    size_t fingerprint;    // of that snapshot
    size_t output_hash;
    int repeats;
  };
  std::map<std::string, Failure> failures_;  // command -> last failure
  Snapshot pre_;
  bool have_pre_ = false;
  std::vector<std::string> pending_stale_;
};

}  // namespace ax
