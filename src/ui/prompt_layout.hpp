#pragma once
#include <algorithm>
#include <string>
#include <vector>
#include "axtui/text.hpp"

namespace ax::ui {
// Visual lines retain byte offsets into the unchanged editor text.
struct PromptLine { size_t begin, end; };
struct PromptLayout {
  std::vector<PromptLine> lines;
  explicit PromptLayout(const std::string& s, int width) {
    width = std::max(2, width);
    size_t start = 0;
    while (start < s.size()) {
      size_t i = start, break_at = start;
      int columns = 0;
      while (i < s.size() && s[i] != '\n') {
        size_t next = i;
        auto c = axtui::next_cluster(s, next);
        if (columns + c.cols > width) break;
        columns += c.cols;
        i = next;
        if (c.bytes == " " || c.bytes == "\t") break_at = i;
      }
      if (i < s.size() && s[i] != '\n' && break_at > start) i = break_at;
      if (i == start && s[i] != '\n') axtui::next_cluster(s, i);
      lines.push_back({start, i});
      if (i < s.size() && s[i] == '\n') start = i + 1;
      else start = i;
      if (start == s.size() && i < s.size() && s[i] == '\n') lines.push_back({start, start});
    }
    if (lines.empty()) lines.push_back({0, 0});
  }
  int line_for(size_t cursor) const {
    for (size_t i = 0; i + 1 < lines.size(); ++i)
      if (cursor < lines[i + 1].begin) return static_cast<int>(i);
    return static_cast<int>(lines.size()) - 1;
  }
  size_t at(const std::string& s, int line, int col) const {
    const auto& l = lines[std::clamp(line, 0, static_cast<int>(lines.size()) - 1)];
    size_t i = l.begin;
    int x = 0;
    while (i < l.end) {
      size_t next = i;
      auto c = axtui::next_cluster(s, next);
      if (col < x + (c.cols + 1) / 2) break;
      x += c.cols;
      i = next;
    }
    return i;
  }
};
}
