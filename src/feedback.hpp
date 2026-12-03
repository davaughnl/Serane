// The feedback layer: notes ax appends to tool results so the model learns
// what happened without spending turns finding out (SPEC.md, F1-F2b).
//   F1  after write_file / edit_file: a parse-only syntax check of that file
//   F2  around mutating bash calls: which workspace files were created, modified, deleted
//   F2b files the model read that changed outside its tools
// It also tracks which files the model has read, so write_file can refuse to
// replace a file it hasn't read or that changed since. That works even with notes turned off.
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
// hidden and build/dependency directories.
struct Snapshot {
  std::map<std::string, FileStamp> files;
  bool ok = false;
  bool git = false;     // listed by git; otherwise by the bounded walk
  std::string problem;  // why there is no snapshot, when !ok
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

  // Why this call must not run ("" if it may): a write_file that would replace
  // a file the model hasn't read all of, or that changed since. Check it before asking
  // for approval and again just before running, since approval can take a while.
  std::string refuse_write(const std::string& name, const json::Value& input) const;

  // Call around every built-in tool execution. Without `notes`, only tracks files.
  // back_to_back: this call and the one before it are bash, and nothing else happened between them: no
  // model request, approval or other tool. Its closing snapshot can then open this one.
  void before(const std::string& name, const json::Value& input, bool notes = true, bool back_to_back = false);
  void after(const std::string& name, const json::Value& input, ToolResult& result,
             const std::atomic<bool>* cancel, bool notes = true);

  // The last after() replaced a read_file result with "Not shown again": the caller must drop the tool's own
  // output too, if it kept that apart.
  bool repeated() const { return repeated_; }

  void clear();  // forget reads (new conversation)
  // The model can no longer see what it read (the conversation was compacted or cut back), so
  // write_file needs it read again. Changes to those files are still reported.
  void forget_content();
  void forget_content(const std::string& abs_path);  // just this file's

 private:
  std::string rel(const std::string& abs) const;
  std::vector<std::string> stale_reads();  // marks them reported

  std::string cwd_;
  struct Read {
    FileStamp stamp;
    bool stale = false;  // changed since, already reported
    bool seen = false;   // all of it read, and not changed since except by the model: write_file may replace it
    std::map<long, long> lines = {};  // until then, the ranges of lines read (first -> last)
    long total = 0;                   // how many lines it has
    long cut_line = 0;                // a line too long for read_file to show in full
  };
  std::map<std::string, Read> reads_;  // abs path -> stamp when last read or written by the model
  Snapshot pre_;                // before the current command; between calls, after the last one
  bool have_pre_ = false;       // pre_ was set up for the current call
  bool reusable_ = false;       // pre_ was taken after the last call
  bool reused_ = false;         // the current call reuses it
  FileStamp read_stamp_;         // taken before a read_file, so a change during it isn't missed
  std::string reported_problem_;  // why changes can't be tracked, as last told to the model
  std::vector<std::string> pending_stale_;
  bool repeated_ = false;
  std::string not_shown_;  // the last read that wasn't shown because it was already, as path:first-last
};

}  // namespace ax
