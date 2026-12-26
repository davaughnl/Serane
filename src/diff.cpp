// One changed block between the common start and end, with a few lines of context.
#include "diff.hpp"

#include <algorithm>

namespace ax {
namespace {

std::vector<std::string> split_lines(const std::string& s) {
  std::vector<std::string> lines;
  for (size_t pos = 0, end = 0; pos < s.size(); pos = end + 1) {
    end = std::min(s.find('\n', pos), s.size());
    lines.push_back(s.substr(pos, end - pos));
  }
  return lines;
}

}  // namespace

std::vector<DiffLine> line_diff(const std::string& before, const std::string& after) {
  constexpr size_t kContext = 3;
  const std::vector<std::string> a = split_lines(before), b = split_lines(after);
  const size_t shorter = std::min(a.size(), b.size());
  size_t head = 0, tail = 0;
  while (head < shorter && a[head] == b[head]) ++head;
  while (tail < shorter - head && a[a.size() - 1 - tail] == b[b.size() - 1 - tail]) ++tail;

  std::vector<DiffLine> out;
  auto add = [&](char kind, const std::vector<std::string>& lines, size_t from, size_t to) {
    for (size_t i = from; i < to; ++i) out.push_back({kind, lines[i]});
  };
  if (head + tail < a.size() || head + tail < b.size()) {
    add(' ', a, head - std::min(head, kContext), head);
    add('-', a, head, a.size() - tail);
    add('+', b, head, b.size() - tail);
    add(' ', a, a.size() - tail, std::min(a.size(), a.size() - tail + kContext));
  }
  const bool newline_after = after.ends_with('\n');
  if (!before.empty() && !after.empty() && before.ends_with('\n') != newline_after)
    out.push_back({'~', newline_after ? "(adds a newline at the end)" : "(removes the newline at the end)"});
  if (out.empty()) out.push_back({'~', "(no changes)"});
  return out;
}

}  // namespace ax
