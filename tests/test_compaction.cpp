#include "compaction.hpp"

#include "expect.hpp"

using namespace ax;
using expect::ok;

namespace {

// What a policy does with a window of this size, after reading `setting` ("" reads nothing).
struct Limit {
  const char* setting;
  int window, threshold;
};

// The rows build on one another: a share replaces a fixed limit.
void thresholds() {
  CompactionPolicy policy;
  for (const Limit& row : {Limit{"", 1000000, 500000},  // 50% by default
                           Limit{"", 200000, 100000},
                           Limit{"", 0, CompactionPolicy::kUnknownWindow},
                           Limit{"70%", 200000, 140000},
                           Limit{"300000", 0, 300000},
                           Limit{"300000", 1000000, 300000},
                           Limit{"300000", 200000, 190000},  // a fixed limit stays inside a smaller window
                           Limit{"40%", 100000, 40000}}) {
    if (*row.setting) ok(policy.parse(row.setting), row.setting);
    ok(policy.threshold(row.window) == row.threshold, "threshold for " + std::to_string(row.window));
  }
}

void settings_are_stored() {
  CompactionPolicy policy;
  ok(policy.parse("70%") && policy.percent == 70, "a share");
  ok(policy.describe() == "70% of the context window", "and how it reads");
  ok(policy.parse("300000") && policy.tokens == 300000, "a fixed limit");
  ok(policy.parse("40%") && policy.tokens == 0, "a share drops the fixed limit");
}

void bad_settings_change_nothing() {
  CompactionPolicy policy;
  policy.parse("40%");
  const CompactionPolicy before = policy;
  for (const char* bad : {"", "%", "0%", "96%", "abc", "50 %", "999", "-5", "1e6", "12.5%"}) {
    ok(!policy.parse(bad), bad);
    ok(policy.percent == before.percent && policy.tokens == before.tokens, "left as it was");
  }
}

}  // namespace

int main() {
  return expect::run("compaction", {{"thresholds", thresholds},
                                    {"settings are stored", settings_are_stored},
                                    {"bad settings", bad_settings_change_nothing}});
}
