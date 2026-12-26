// Finds where the most distinctive requested line almost occurs, and shows the first difference from there.
#include "edit_hint.hpp"

#include <algorithm>
#include <vector>

#include "tools.hpp"
#include "util.hpp"

namespace ax {
namespace {

using View = std::string_view;

constexpr size_t kMaxWanted = 24;   // requested lines that are compared
constexpr size_t kMaxScored = 512;  // bytes of a line that count towards its likeness
constexpr double kMinScore = 0.54;

// The first `limit` lines, without their endings.
std::vector<View> lines_of(View text, size_t limit = View::npos) {
  std::vector<View> lines;
  while (!text.empty() && lines.size() < limit) {
    const size_t end = text.find('\n');
    View line = text.substr(0, end);
    text.remove_prefix(end == View::npos ? text.size() : end + 1);
    if (line.ends_with('\r')) line.remove_suffix(1);
    lines.push_back(line);
  }
  return lines;
}

View core(View line) { return trimmed_view(line, " \t\r"); }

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

// The index in `file` where the requested lines would start, judged by the line `wanted[anchor]` alone.
// file.size() if nothing is close enough.
size_t likely_start(const std::vector<View>& file, const std::vector<View>& wanted, size_t anchor) {
  Similarity similarity(core(wanted[anchor]).substr(0, kMaxScored));
  double best = kMinScore;
  size_t start = file.size();
  for (size_t i = anchor; i < file.size() && best < 1; ++i) {
    const double score = similarity.score(core(file[i]).substr(0, kMaxScored));
    if (score > best) best = score, start = i - anchor;
  }
  return start;
}

std::string excerpt(View s) {
  return clip_text(std::string(s.substr(0, 180)), 177) + (s.size() > 177 ? "…" : "");
}

}  // namespace

std::string edit_hint(View data, View expected) {
  const std::vector<View> wanted = lines_of(expected, kMaxWanted);
  // The longest requested line says the most about where they belong.
  const auto longest = std::max_element(wanted.begin(), wanted.end(),
                                        [](View a, View b) { return core(a).size() < core(b).size(); });
  if (longest == wanted.end() || core(*longest).empty()) return {};
  const std::vector<View> file = lines_of(data);
  const size_t start = likely_start(file, wanted, static_cast<size_t>(longest - wanted.begin()));
  if (start == file.size()) return {};
  for (size_t i = 0; i < wanted.size(); ++i) {
    const View actual = start + i < file.size() ? file[start + i] : View();
    if (wanted[i] == actual) continue;
    return " Possible match starting at line " + std::to_string(start + 1) + ". First difference at line " +
           std::to_string(start + i + 1) + " (- requested, + file):\n- " + excerpt(wanted[i]) + "\n+ " + excerpt(actual);
  }
  return {};
}

}  // namespace ax
