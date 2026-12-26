// Finds where the most distinctive requested line almost occurs, and shows the first difference from there.
#include "edit_hint.hpp"

#include <vector>

#include "tools.hpp"
#include "util.hpp"

namespace ax {
namespace {

using View = std::string_view;

// Removes the first line from `data` and returns it, without its line ending.
View take_line(View& data) {
  const size_t end = data.find('\n');
  View line = data.substr(0, end);
  data.remove_prefix(end == View::npos ? data.size() : end + 1);
  if (line.ends_with('\r')) line.remove_suffix(1);
  return line;
}

// Character pairs survive small spelling and whitespace changes. Only the reference's pairs are counted,
// and the counts are restored after each candidate, so one pass over the file is enough.
class Similarity {
 public:
  explicit Similarity(View reference) : ref_(reference) {
    for (size_t i = 1; i < ref_.size(); ++i) ++pairs_[key(ref_, i)];
  }

  double score(View candidate) {
    if (candidate == ref_) return 1;
    if (ref_.size() < 3 || candidate.size() < ref_.size() / 2 || candidate.size() > ref_.size() * 2) return 0;
    size_t hits = 0;
    for (size_t i = 1; i < candidate.size(); ++i)
      if (--pairs_[key(candidate, i)] >= 0) ++hits;
    for (size_t i = 1; i < candidate.size(); ++i) ++pairs_[key(candidate, i)];
    return 2.0 * hits / (ref_.size() + candidate.size() - 2);
  }

 private:
  static size_t key(View s, size_t i) {
    return static_cast<unsigned char>(s[i - 1]) * 256u + static_cast<unsigned char>(s[i]);
  }
  View ref_;
  std::vector<int> pairs_ = std::vector<int>(65536);
};

std::string excerpt(View s) {
  return clip_text(std::string(s.substr(0, 180)), 177) + (s.size() > 177 ? "…" : "");
}

}  // namespace

std::string edit_hint(View data, View expected) {
  std::vector<View> wanted;
  size_t anchor = 0;  // the longest requested line
  while (!expected.empty() && wanted.size() < 24) {
    wanted.push_back(take_line(expected));
    if (trimmed_view(wanted.back(), " \t\r").size() > trimmed_view(wanted[anchor], " \t\r").size())
      anchor = wanted.size() - 1;
  }
  if (wanted.empty() || trimmed_view(wanted[anchor], " \t\r").empty()) return {};
  Similarity similarity(trimmed_view(wanted[anchor], " \t\r").substr(0, 512));
  size_t number = 0, start = 0;  // line numbers, from 1
  double best = 0.54;
  for (View rest = data; !rest.empty();) {
    const View candidate = trimmed_view(take_line(rest), " \t\r");
    if (++number <= anchor) continue;
    const double match = similarity.score(candidate.substr(0, 512));
    if (match <= best) continue;
    best = match;
    start = number - anchor;
    if (match == 1) break;
  }
  if (!start) return {};
  for (size_t n = 1; n < start; ++n) take_line(data);
  for (size_t i = 0; i < wanted.size(); ++i) {
    const View actual = take_line(data);
    if (wanted[i] != actual)
      return " Possible match starting at line " + std::to_string(start) + ". First difference at line " +
             std::to_string(start + i) + " (- requested, + file):\n- " + excerpt(wanted[i]) + "\n+ " + excerpt(actual);
  }
  return {};
}

}  // namespace ax
