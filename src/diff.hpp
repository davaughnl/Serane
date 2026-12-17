// Line diffs, as approvals show them.
#pragma once

#include <string>
#include <vector>

namespace ax {

// A line diff: ' ' context, '-' removed, '+' added, '~' a note. Nothing that changes is left out.
struct DiffLine {
  char kind;
  std::string text;
};
std::vector<DiffLine> line_diff(const std::string& before, const std::string& after);

}  // namespace ax
