#include "turn_summary.hpp"

#include <cstdio>

#include "agent.hpp"
#include "term_ui.hpp"

namespace ax {

std::string fmt_seconds(double s) {
  char b[32];
  if (s >= 60) std::snprintf(b, sizeof b, "%dm %02ds", static_cast<int>(s) / 60, static_cast<int>(s) % 60);
  else std::snprintf(b, sizeof b, "%.1fs", s);
  return b;
}

std::string fmt_cost(double d) {
  if (d < 0.001) return "<$0.001";
  char b[32];
  std::snprintf(b, sizeof b, d < 0.1 ? "$%.3f" : "$%.2f", d);
  return b;
}

namespace {
int64_t prompt_tokens(const Usage& u) { return u.input + u.cache_read + u.cache_write; }

std::string cached_share(const Usage& u) {
  char b[32];
  std::snprintf(b, sizeof b, "%.0f%% cached", 100.0 * static_cast<double>(u.cache_read) / static_cast<double>(prompt_tokens(u)));
  return b;
}

std::string start(const TurnStats& s) {
  return fmt_seconds(s.seconds) + " · " + std::to_string(s.requests) + (s.requests == 1 ? " request" : " requests");
}
}  // namespace

std::string turn_summary(const TurnStats& s) {
  const Usage& u = s.usage;
  return start(s) + " · in " + fmt_tokens(u.input) + " (cache read " + fmt_tokens(u.cache_read) + ", write " +
         fmt_tokens(u.cache_write) + (prompt_tokens(u) > 0 ? ", " + cached_share(u) : "") + ") · out " + fmt_tokens(u.output) +
         (s.cost ? " · " + fmt_cost(*s.cost) : "");
}

std::string short_turn_summary(const TurnStats& s) {
  const Usage& u = s.usage;
  return start(s) + " · " + fmt_tokens(prompt_tokens(u)) + " in" + (u.cache_read > 0 ? " (" + cached_share(u) + ")" : "") + " · " +
         fmt_tokens(u.output) + " out" + (s.cost ? " · " + fmt_cost(*s.cost) : "");
}

}  // namespace ax
