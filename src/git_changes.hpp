// What git says has changed in the working tree since the last commit, for reviewing it: the files, and
// each one's diff. Runs git the way the feedback layer does (git_safe_env: no hooks, fsmonitor or index writes).
#pragma once

#include <atomic>
#include <string>
#include <vector>

#include "diff.hpp"

namespace ax {

struct ChangedFile {
  std::string path, from;  // `from`: the old path of a rename, or ""
  // 'M' modified, 'A' added, 'D' deleted, 'R' renamed, 'U' conflicted, '?' untracked.
  char status = 'M';
  bool staged = false;     // some of it is in the index
  int added = -1, removed = -1;  // lines; -1 if unknown, such as for binary files
};

struct GitChanges {
  bool repo = false;     // false outside a git repository, or if git couldn't be run
  std::string branch;    // "" when detached or there are no commits yet
  std::string error;     // why it couldn't be read, if it couldn't
  std::vector<ChangedFile> files;
  int added = 0, removed = 0;
};

struct FileDiff {
  std::string path;
  std::vector<DiffLine> lines;  // ' ', '+', '-', and '~' for each hunk's @@ line or a note
  bool binary = false, cut = false;  // `cut`: longer than shown
};

// `stop` cancels: what was read so far is returned.
GitChanges read_git_changes(const std::string& cwd, const std::atomic<bool>* stop = nullptr);
// One file's changes against the last commit, or all of it for a new file.
FileDiff read_file_diff(const std::string& cwd, const ChangedFile& file, const std::atomic<bool>* stop = nullptr);

// Parsing, exposed for tests.
std::vector<ChangedFile> parse_porcelain(const std::string& z, std::string& branch);
void apply_numstat(const std::string& z, std::vector<ChangedFile>& files);
FileDiff parse_unified(const std::string& path, const std::string& out, size_t max_lines);

}  // namespace ax
