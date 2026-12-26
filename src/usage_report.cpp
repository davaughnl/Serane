#include "usage_report.hpp"

#include <ctime>
#include <fstream>
#include <map>

#include "json.hpp"
#include "stream.hpp"
#include "term_ui.hpp"
#include "turn_summary.hpp"

namespace ax {

namespace {
struct Total {
  Usage used;
  double cost = 0;
  int priced = 0, unpriced = 0;
  bool plan = false;  // covered by a subscription
};
}  // namespace

int print_usage_report(const std::string& log, Term& term) {
  if (log.empty()) {
    term.out("the usage log is off (SERANE_USAGE_LOG=off), so there are no totals\n");
    return 0;
  }
  std::map<std::string, Total> totals;  // by "day  provider/model"
  std::ifstream in(log);
  for (std::string line; std::getline(in, line);) {
    json::Value r;
    if (!json::try_parse(line, r)) continue;
    const auto count = [&](const char* key) { return static_cast<int64_t>(r[key].as_num()); };
    const Usage u{count("input"), count("output"), count("cache_read"), count("cache_write"), 0};
    if (!u.input && !u.output && !u.cache_read && !u.cache_write) continue;  // a failed request
    const std::time_t when = static_cast<std::time_t>(r["time"].as_num());
    std::tm tm{};
    localtime_r(&when, &tm);
    char day[16];
    std::strftime(day, sizeof day, "%Y-%m-%d", &tm);
    const std::string& provider = r["provider"].as_str();
    Total& t = totals[std::string(day) + "  " + provider + "/" + r["model"].as_str()];
    t.used += u;
    if (provider == "chatgpt") t.plan = true;
    else if (r["cost_usd"].is_null()) ++t.unpriced;
    else t.cost += r["cost_usd"].as_num(), ++t.priced;
  }
  if (totals.empty()) term.out("no usage logged yet\n");
  double cost = 0;
  int unpriced = 0;
  for (const auto& [name, t] : totals) {
    cost += t.cost;
    unpriced += t.unpriced;
    std::string price = t.plan ? "ChatGPT plan" : t.priced ? fmt_cost(t.cost) : "unknown";
    if (t.priced && t.unpriced) price += " plus " + std::to_string(t.unpriced) + " request(s) of unknown price";
    term.out(name + "  input " + fmt_tokens(t.used.input) + " · cache read " + fmt_tokens(t.used.cache_read) +
             " · cache write " + fmt_tokens(t.used.cache_write) + " · output " + fmt_tokens(t.used.output) + " · cost " +
             price + "\n");
  }
  if (!totals.empty())
    term.out("total cost " + fmt_cost(cost) +
             (unpriced ? ", not counting " + std::to_string(unpriced) + " request(s) of unknown price" : "") +
             " (list prices)\n");
  return 0;
}

}  // namespace ax
