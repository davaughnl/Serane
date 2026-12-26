#pragma once

#include <map>
#include <string>
#include <vector>

#include "tools.hpp"

namespace ax {

// Only offsets are used. The caller reads snippets from the regular files it approved.
struct RegexHits {
  std::map<std::string, std::map<long, size_t>> by_path;  // line -> column of its first match, from 0
  std::string error;
  bool more = false;
};

RegexHits regex_search(const ToolContext& ctx, const std::string& pattern,
                       const std::vector<std::string>& paths, size_t offset);

}  // namespace ax
