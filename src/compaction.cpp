#include "compaction.hpp"

#include <algorithm>
#include <charconv>

namespace ax {

bool CompactionPolicy::parse(std::string_view text) {
  const bool share = !text.empty() && text.back() == '%';
  if (share) text.remove_suffix(1);
  int64_t n = 0;
  auto [end, err] = std::from_chars(text.data(), text.data() + text.size(), n);
  if (text.empty() || err != std::errc() || end != text.data() + text.size()) return false;
  if (share) {
    if (n < 1 || n > kMaxPercent) return false;
    percent = static_cast<int>(n);
    tokens = 0;
  } else {
    if (n < 1000) return false;
    tokens = n;
  }
  return true;
}

int64_t CompactionPolicy::threshold(int64_t window) const {
  if (tokens > 0) return window > 0 ? std::min(tokens, window * kMaxPercent / 100) : tokens;
  return window > 0 ? window * percent / 100 : kUnknownWindow;
}

std::string CompactionPolicy::describe() const {
  return tokens > 0 ? std::to_string(tokens) + " tokens" : std::to_string(percent) + "% of the context window";
}

}  // namespace ax
