#include "edit_hint.hpp"
#include "tools.hpp"

#include <algorithm>
#include <vector>

namespace ax {
namespace {
using View = std::string_view;

View trim(View s) {
  auto a = s.find_first_not_of(" \t\r");
  return a == s.npos ? View{} : s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
}

View line(View& data) {
  size_t end = data.find('\n');
  View part = data.substr(0, end);
  data.remove_prefix(end == data.npos ? data.size() : end + 1);
  if (part.ends_with('\r')) part.remove_suffix(1);
  return part;
}

// Character pairs survive small spelling and whitespace changes. Count only pairs in
// the reference line and restore the counts between candidates. One pass over the file.
class Similarity {
 public:
  explicit Similarity(View reference) : ref_(reference) {
    for (size_t i = 1; i < ref_.size(); ++i) ++pairs_[key(ref_, i)];
  }

  double score(View candidate) {
    if (candidate == ref_) return 1;
    if (ref_.size() < 3 || candidate.size() < ref_.size()/2 || candidate.size() > ref_.size()*2) return 0;
    size_t hits = 0;
    for (size_t i = 1; i < candidate.size(); ++i)
      if (--pairs_[key(candidate, i)] >= 0) ++hits;
    for (size_t i = 1; i < candidate.size(); ++i) ++pairs_[key(candidate, i)];
    return 2.0 * hits / (ref_.size() + candidate.size() - 2);
  }

 private:
  static size_t key(View s, size_t i) {
    return static_cast<unsigned char>(s[i-1]) * 256u + static_cast<unsigned char>(s[i]);
  }
  View ref_;
  std::vector<int> pairs_ = std::vector<int>(65536);
};

std::string excerpt(View s) {
  return clip_text(std::string(s.substr(0, 180)), 177) + (s.size() > 177 ? "…" : "");
}
}

std::string edit_hint(View data, View expected) {
  std::vector<View> wanted;
  size_t anchor = 0;
  while (!expected.empty() && wanted.size() < 24) {
    wanted.push_back(line(expected));
    if (trim(wanted.back()).size() > trim(wanted[anchor]).size()) anchor = wanted.size() - 1;
  }
  if (wanted.empty() || trim(wanted[anchor]).empty()) return {};
  Similarity similarity(trim(wanted[anchor]).substr(0, 512));
  size_t number = 0, best = 0;
  double score = 0.54;
  for (View rest = data; !rest.empty();) {
    View candidate = trim(line(rest));
    ++number;
    if (number <= anchor) continue;
    double match = similarity.score(candidate.substr(0, 512));
    if (match > score) {
      score = match;
      best = number - anchor;
      if (match == 1) break;
    }
  }
  if (!best) return {};
  for (size_t n = 1; n < best; ++n) line(data);
  for (size_t i = 0; i < wanted.size(); ++i) {
    View actual = line(data);
    if (wanted[i] != actual)
      return " Possible match starting at line " + std::to_string(best) +
             ". First difference at line " + std::to_string(best + i) +
             " (- requested, + file):\n- " + excerpt(wanted[i]) + "\n+ " + excerpt(actual);
  }
  return {};
}
}
