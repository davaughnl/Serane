#include "compaction.hpp"

#include <algorithm>
#include <charconv>
#include <optional>

namespace ax {
namespace {

// All of `text` as a number; empty text isn't one.
std::optional<int64_t> whole_number(std::string_view text) {
  const char* const stop = text.data() + text.size();
  int64_t n = 0;
  const auto [end, err] = std::from_chars(text.data(), stop, n);
  if (err != std::errc() || end != stop) return {};
  return n;
}

}  // namespace

bool CompactionPolicy::parse(std::string_view text) {
  if (!text.empty() && text.back() == '%') {
    const auto share = whole_number(text.substr(0, text.size() - 1));
    if (!share || *share < 1 || *share > kMaxPercent) return false;
    percent = static_cast<int>(*share);
    tokens = 0;
  } else {
    const auto count = whole_number(text);
    if (!count || *count < 1000) return false;
    tokens = *count;  // percent stays as it was, unused while tokens is set
  }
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
