#include "compaction.hpp"

#include <cstdio>

using namespace ax;

static int failures = 0;
#define CHECK(test) do { if (!(test)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #test); ++failures; } } while (0)

int main() {
  CompactionPolicy p;
  CHECK(p.threshold(1000000) == 500000 && p.threshold(200000) == 100000);  // 50% by default
  CHECK(p.threshold(0) == CompactionPolicy::kUnknownWindow);               // the window isn't known

  CHECK(p.parse("70%") && p.percent == 70 && p.threshold(200000) == 140000 && p.describe() == "70% of the context window");
  CHECK(p.parse("300000") && p.tokens == 300000 && p.threshold(0) == 300000 && p.threshold(1000000) == 300000);
  CHECK(p.threshold(200000) == 190000);  // a fixed limit stays inside a smaller window
  CHECK(p.parse("40%") && p.tokens == 0 && p.threshold(100000) == 40000);  // a share replaces a fixed limit

  const CompactionPolicy before = p;
  for (const char* bad : {"", "%", "0%", "96%", "abc", "50 %", "999", "-5", "1e6", "12.5%"}) {
    CHECK(!p.parse(bad));
    CHECK(p.percent == before.percent && p.tokens == before.tokens);
  }
  if (failures) return 1;
  std::puts("all compaction tests passed");
}
