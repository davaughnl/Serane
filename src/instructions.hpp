// Project instructions from AGENTS.md, or CLAUDE.md in a folder without one. The user's file and those from
// the repository root down to cwd go with the first message, and again after compaction drops it. Deeper
// ones go with the first file tool result from their folder. Earlier history is never changed.
#pragma once

#include <set>
#include <string>
#include <vector>

#include "json.hpp"

namespace ax {

class Instructions {
 public:
  explicit Instructions(std::string cwd = "");

  // The conversation no longer has any instructions (new, or just compacted).
  void reset();

  struct Loaded {
    std::string text;                   // "" if there is nothing to add
    std::vector<std::string> paths;     // files included
    std::vector<std::string> warnings;  // files that were skipped, and why
  };
  // The user's and project's files, once after each reset().
  Loaded start();
  // Files for the folder of a successful read_file, write_file or edit_file that aren't loaded yet.
  Loaded for_tool(const std::string& name, const json::Value& input);

 private:
  void load_dirs(const std::string& dir, Loaded& out);  // from the root down to dir
  // For a file at path; whole if the model just saw or wrote all of it.
  void load_for(const std::string& path, bool whole, Loaded& out);

  std::string cwd_, root_;  // symlinks resolved; root_ is the repository's, or cwd
  bool due_ = true;
  std::set<std::string> done_;  // folders already loaded or found to have nothing
};

}  // namespace ax
