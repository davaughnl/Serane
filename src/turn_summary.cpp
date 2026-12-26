#include "turn_summary.hpp"

#include <cstdio>

#include "agent.hpp"
#include "term_ui.hpp"

namespace ax {
namespace {
std::string number(const char* format, double value) {
  char b[32];
  std::snprintf(b, sizeof b, format, value);
  return b;
}

int64_t prompt_tokens(const Usage& u) { return u.input + u.cache_read + u.cache_write; }

std::string cached_share(const Usage& u) {
  return number("%.0f%% cached", 100.0 * static_cast<double>(u.cache_read) / static_cast<double>(prompt_tokens(u)));
}

// The time and request count, the tokens as given, and the cost if it is known.
std::string summary_line(const TurnStats& s, const std::string& tokens) {
  std::string line = fmt_seconds(s.seconds) + " · " + std::to_string(s.requests);
  line += s.requests == 1 ? " request" : " requests";
  line += " · " + tokens;
  if (s.cost) line += " · " + fmt_cost(*s.cost);
  return line;
}
}  // namespace

std::string fmt_seconds(double s) {
  if (s < 60) return number("%.1fs", s);
  char b[32];
  std::snprintf(b, sizeof b, "%dm %02ds", static_cast<int>(s) / 60, static_cast<int>(s) % 60);
  return b;
}

std::string fmt_cost(double d) { return d < 0.001 ? "<$0.001" : number(d < 0.1 ? "$%.3f" : "$%.2f", d); }

std::string turn_summary(const TurnStats& s) {
  const Usage& u = s.usage;
  std::string cache = "cache read " + fmt_tokens(u.cache_read) + ", write " + fmt_tokens(u.cache_write);
  if (prompt_tokens(u) > 0) cache += ", " + cached_share(u);
  return summary_line(s, "in " + fmt_tokens(u.input) + " (" + cache + ") · out " + fmt_tokens(u.output));
}

std::string short_turn_summary(const TurnStats& s) {
  const Usage& u = s.usage;
  std::string in = fmt_tokens(prompt_tokens(u)) + " in";
  if (u.cache_read > 0) in += " (" + cached_share(u) + ")";
  return summary_line(s, in + " · " + fmt_tokens(u.output) + " out");
}

}  // namespace ax
