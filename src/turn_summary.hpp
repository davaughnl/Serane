// What a finished turn took, in one line, for every interface.
#pragma once

#include <string>

namespace ax {

struct TurnStats;

std::string fmt_seconds(double s);  // "4.2s", "3m 05s"
std::string fmt_cost(double dollars);  // "$0.042", "$1.20", "<$0.001"
// "12.3s · 3 requests · in 1.2k (cache read 40.1k, write 2.0k, 93% cached) · out 850 · $0.042"
std::string turn_summary(const TurnStats& stats);
// The same with less detail: "12.3s · 3 requests · 43.3k in (93% cached) · 850 out · $0.042"
std::string short_turn_summary(const TurnStats& stats);

}  // namespace ax
