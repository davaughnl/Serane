#include "fold.hpp"
#include "util.hpp"

#include <algorithm>
#include <vector>

namespace ax {

namespace {

constexpr size_t kHeadLines = 2;       // first lines kept: usually what the output is
constexpr size_t kTailLines = 3;       // last lines kept: usually how it ended
constexpr size_t kMaxPinned = 16;      // lines kept for what they say
constexpr size_t kMaxPinnedLen = 260;  // longer lines are rarely a message

// Thresholds and the break-even test follow caveman's Anthropic figures.
constexpr int64_t kMinSaveCold = 2500;   // tokens, when the cache has expired anyway
constexpr int64_t kMinSaveHot = 10000;   // tokens, while it is warm
constexpr size_t kMinCandidatesHot = 12;
constexpr int kCooldown = 18;            // requests between folds while warm

// Whether the first 400 bytes of a line, lowercased, contain any of `words`.
bool mentions(std::string_view line, std::initializer_list<std::string_view> words) {
  const std::string low = lowered(line.substr(0, 400));
  for (std::string_view word : words)
    if (low.find(word) != std::string::npos) return true;
  return false;
}

// Test totals and results: "12 passed", "test result: ok", "Ran 40 tests", "--- PASS".
bool test_line(std::string_view line) {
  return mentions(line, {"passed", "test result", "tests ran", "ran ", "--- pass", "--- fail", "ok  "});
}

bool empty_line(std::string_view line) { return blank(line, " \t\r"); }

// The lines of `body`, without the empty ones at its end.
std::vector<std::string_view> lines_of(std::string_view body) {
  std::vector<std::string_view> lines;
  for (;;) {
    const size_t nl = body.find('\n');
    lines.push_back(body.substr(0, nl));
    if (nl == std::string_view::npos) break;
    body.remove_prefix(nl + 1);
  }
  while (!lines.empty() && empty_line(lines.back())) lines.pop_back();
  return lines;
}

// Marks up to `most` non-empty lines, taking them in the order given by `index(k)` for k from 0.
template <class Index>
void keep_first(const std::vector<std::string_view>& lines, std::vector<bool>& keep, size_t most, Index index) {
  for (size_t k = 0, kept = 0; k < lines.size() && kept < most; ++k) {
    const size_t i = index(k);
    if (empty_line(lines[i])) continue;
    keep[i] = true;
    ++kept;
  }
}

// Marks lines from the middle that are worth keeping for what they say.
void keep_pinned(const std::vector<std::string_view>& lines, std::vector<bool>& keep) {
  for (size_t i = 0, pinned = 0; i < lines.size() && pinned < kMaxPinned; ++i) {
    const std::string_view line = lines[i];
    if (keep[i] || empty_line(line) || line.size() > kMaxPinnedLen) continue;
    if (!notable_line(line) && !test_line(line)) continue;
    keep[i] = true;
    ++pinned;
  }
}

}  // namespace

bool notable_line(std::string_view line) {
  return line.size() >= 4 && mentions(line, {"error", "fail", "fatal", "panic", "exception", "traceback", "warning",
                                             "assert", "undefined reference", "segmentation fault", "caused by", "abort"});
}

std::string fold_text(const std::string& body, const std::string& header) {
  const std::vector<std::string_view> lines = lines_of(body);
  const size_t n = lines.size();
  if (n <= 8) return "";

  std::vector<bool> keep(n, false);
  keep_first(lines, keep, kHeadLines, [](size_t k) { return k; });
  keep_first(lines, keep, kTailLines, [n](size_t k) { return n - 1 - k; });
  keep_pinned(lines, keep);

  std::string out = header;
  size_t left_out = 0;  // lines since the last one kept
  const auto note_gap = [&] {
    if (!left_out) return;
    out += "\n… " + std::to_string(left_out) + (left_out == 1 ? " line" : " lines") + " left out …";
    left_out = 0;
  };
  for (size_t i = 0; i < n; ++i) {
    if (!keep[i]) {
      ++left_out;
      continue;
    }
    note_gap();
    out += '\n';
    out += lines[i];
  }
  note_gap();
  return out.size() * 2 <= body.size() ? out : "";
}

bool fold_pays(const FoldCosts& c) {
  if (c.savings < kMinSaveCold) return false;
  if (c.cache_cold) return true;
  if (c.candidates < kMinCandidatesHot || c.savings < kMinSaveHot || c.since_last < kCooldown) return false;
  // Each later request reads `savings` fewer tokens from the cache; this one writes the cache again
  // from the first folded message instead of reading it. How many requests are left is a guess that
  // grows with the conversation.
  const double left = std::clamp(0.35 * c.requests, 8.0, 20.0);
  const double benefit = c.read * static_cast<double>(c.savings) * left;
  const double cost = std::max(0.0, c.write - c.read) * static_cast<double>(c.suffix);
  return benefit > 1.6 * cost;
}

}  // namespace ax
