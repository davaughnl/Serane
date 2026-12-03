#include "fold.hpp"

#include <algorithm>
#include <cctype>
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

std::string lower(std::string_view s) {
  std::string out(s.substr(0, 400));
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

bool blank(std::string_view s) { return s.find_first_not_of(" \t\r") == std::string_view::npos; }

// Test totals and results: "12 passed", "test result: ok", "Ran 40 tests", "--- PASS".
bool test_line(std::string_view line) {
  const std::string low = lower(line);
  for (const char* w : {"passed", "test result", "tests ran", "ran ", "--- pass", "--- fail", "ok  "})
    if (low.find(w) != std::string::npos) return true;
  return false;
}

}  // namespace

bool notable_line(std::string_view line) {
  static constexpr std::string_view kWords[] = {"error", "fail", "fatal", "panic", "exception", "traceback",
                                                "warning", "assert", "undefined reference", "segmentation fault",
                                                "caused by", "abort"};
  if (line.size() < 4) return false;
  const std::string low = lower(line);
  for (std::string_view w : kWords)
    if (low.find(w) != std::string::npos) return true;
  return false;
}

std::string fold_text(const std::string& body, const std::string& header) {
  std::vector<std::string_view> lines;
  for (size_t pos = 0; pos <= body.size();) {
    size_t end = body.find('\n', pos);
    if (end == std::string::npos) end = body.size();
    lines.emplace_back(body.data() + pos, end - pos);
    pos = end + 1;
  }
  while (!lines.empty() && blank(lines.back())) lines.pop_back();
  const size_t n = lines.size();
  if (n <= 8) return "";

  std::vector<bool> keep(n, false);
  for (size_t i = 0, kept = 0; i < n && kept < kHeadLines; ++i)
    if (!blank(lines[i])) keep[i] = true, ++kept;
  for (size_t i = n, kept = 0; i > 0 && kept < kTailLines; --i)
    if (!blank(lines[i - 1])) keep[i - 1] = true, ++kept;
  for (size_t i = 0, pinned = 0; i < n && pinned < kMaxPinned; ++i) {
    if (keep[i] || blank(lines[i]) || lines[i].size() > kMaxPinnedLen) continue;
    if (notable_line(lines[i]) || test_line(lines[i])) keep[i] = true, ++pinned;
  }

  std::string out = header;
  for (size_t i = 0; i < n;) {
    out += '\n';
    if (keep[i]) {
      out.append(lines[i]);
      ++i;
      continue;
    }
    size_t j = i;
    while (j < n && !keep[j]) ++j;
    out += "… " + std::to_string(j - i) + (j - i == 1 ? " line" : " lines") + " left out …";
    i = j;
  }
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
