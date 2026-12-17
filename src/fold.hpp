// Shrinking what the model reads again and again: lines worth keeping from long
// output, and folding older tool results once the prompt cache makes that pay.
// After caveman's "aged tool output" compaction (github.com/JuliusBrussee/caveman,
// Apache-2.0), rewritten for pikachu.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace ax {

// Whether a line of output reads like an error, a failure or a warning.
bool notable_line(std::string_view line);

// The first marker of a folded result, so it isn't folded again.
inline constexpr std::string_view kFoldedMark = "[pikachu folded this older result";

// An older tool result cut down to its first lines, the lines that mention errors, warnings or
// test totals, and its last lines, with counts of what was left out, after `header`.
// "" if that wouldn't at least halve it.
std::string fold_text(const std::string& body, const std::string& header);

// Whether folding older results is worth rewriting the cached prompt from the first of them.
struct FoldCosts {
  double read = 0.1, write = 1.25;  // cache read and write prices, as multiples of the input price
  bool cache_cold = false;          // the cache has expired, or there is none: rewriting costs nothing more
  int64_t savings = 0;              // tokens each later request no longer sends
  int64_t suffix = 0;               // tokens from the first folded message to the end, once folded
  size_t candidates = 0;            // older results that could be folded
  int requests = 0;                 // made in this conversation
  int since_last = 0;               // since the last fold
};
bool fold_pays(const FoldCosts& c);

}  // namespace ax
