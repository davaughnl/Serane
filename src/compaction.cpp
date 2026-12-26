#include "compaction.hpp"

#include <algorithm>
#include <charconv>

namespace ax {

bool CompactionPolicy::parse(std::string_view text) {
  const bool share = !text.empty() && text.back() == '%';
  if (share) text.remove_suffix(1);
  const char* const stop = text.data() + text.size();
  int64_t n = 0;
  const auto [end, err] = std::from_chars(text.data(), stop, n);
  if (err != std::errc() || end != stop) return false;  // empty text is an error too
  if (share ? n < 1 || n > kMaxPercent : n < 1000) return false;
  if (share) percent = static_cast<int>(n);
  tokens = share ? 0 : n;
  return true;
}

int64_t CompactionPolicy::threshold(int64_t window) const {
  if (window <= 0) return tokens > 0 ? tokens : kUnknownWindow;
  return tokens > 0 ? std::min(tokens, window * kMaxPercent / 100) : window * percent / 100;
}

std::string CompactionPolicy::describe() const {
  return tokens > 0 ? std::to_string(tokens) + " tokens" : std::to_string(percent) + "% of the context window";
}

}  // namespace ax
