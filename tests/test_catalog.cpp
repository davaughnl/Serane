// Catalog prices: what a request costs at list prices, and the models that have no price.
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "catalog.hpp"
#include "stream.hpp"

using namespace ax;

namespace {

struct Tokens {
  int input = 0, cache_read = 0, cache_write = 0, output = 0;
};

struct Priced {
  const char *what, *provider, *model;
  Tokens tokens;
  double dollars_per_million;  // the expected cost, times a million
  bool long_writes = false;
};

struct Unpriced {
  const char *why, *provider, *model;
};

// The largest request of a real run with gpt-5.6-luna.
constexpr Tokens kLunaRun{4505, 93312, 0, 2808};
constexpr double kLunaCost = 4505 * 0.2 + 93312 * 0.02 + 2808 * 1.2;

const std::vector<Priced> kPriced = {
    {"a real request", "chatgpt", "gpt-5.6-luna", kLunaRun, kLunaCost},
    {"a vendor prefix and the API provider", "openai", "openai/gpt-5.6-luna", kLunaRun, kLunaCost},
    // Prompts over 272K cost 2x input and 1.5x output: a 250,000-token one, then a 300,000-token one.
    {"under 272K", "chatgpt", "gpt-5.6-luna", {200000, 50000}, 200000 * 0.2 + 50000 * 0.02},
    {"over 272K", "chatgpt", "gpt-5.6-luna", {200000, 100000, 0, 1000},
     (200000 * 0.2 + 100000 * 0.02) * 2 + 1000 * 1.2 * 1.5},
    // Haiku prompts over 100K cost 5x everything: a 110,000-token one, then an 80,000-token one.
    {"Haiku over 100K", "anthropic", "claude-haiku-5-5", {50000, 60000, 0, 1000},
     (50000 * 0.1 + 60000 * 0.01) * 5 + 1000 * 0.5 * 5},
    {"Haiku under 100K", "anthropic", "claude-haiku-5-5", {50000, 30000, 0, 1000},
     50000 * 0.1 + 30000 * 0.01 + 1000 * 0.5},
    // Opus 5.5 is $4 input and $20 output; cache writes are 1.25x for 5 minutes and 2x for an hour.
    {"5-minute writes", "anthropic", "anthropic/claude-opus-5.5-20261101", {1000, 0, 1000, 1000},
     1000 * 4 + 1000 * 4 * 1.25 + 1000 * 20},
    {"hour writes", "anthropic", "claude-opus-5-5", {1000, 0, 1000, 1000}, 1000 * 4 + 1000 * 4 * 2 + 1000 * 20, true},
    // gpt-6.3-astra: cached input is 0.05x, and a 12-hour write costs 2.5x.
    {"astra request", "chatgpt", "gpt-6.3-astra", {2000, 16000, 0, 300}, 2000 * 8 + 16000 * 0.4 + 300 * 40},
    {"astra 12-hour writes", "chatgpt", "gpt-6.3-astra", {1000, 0, 1000}, 1000 * 8 + 1000 * 8 * 2.5, true},
};

const std::vector<Unpriced> kUnpriced = {
    {"gpt-5.4 has no price in the catalog", "chatgpt", "gpt-5.4-nano"},
    {"another provider's prices are unknown", "openrouter", "gpt-5.6-luna"},
    {"the gateway's prices are unknown", "vercel", "anthropic/claude-opus-5.5"},
    {"an unlisted Claude has no price", "anthropic", "claude-unlisted-9"},
};

Usage usage(const Tokens& t) {
  Usage u;
  u.input = t.input, u.cache_read = t.cache_read, u.cache_write = t.cache_write, u.output = t.output;
  return u;
}

}  // namespace

int main() {
  int failures = 0;
  for (const Priced& p : kPriced) {
    const auto cost = request_cost(model_info(p.provider, p.model), usage(p.tokens), p.long_writes);
    if (cost && std::fabs(*cost - p.dollars_per_million / 1e6) < 1e-12) continue;
    std::fprintf(stderr, "FAIL %s: %s, want %f\n", p.what, cost ? std::to_string(*cost).c_str() : "no price",
                 p.dollars_per_million / 1e6);
    ++failures;
  }
  for (const Unpriced& p : kUnpriced) {
    if (!request_cost(model_info(p.provider, p.model), usage({1000, 0, 0, 1000}), false)) continue;
    std::fprintf(stderr, "FAIL %s\n", p.why);
    ++failures;
  }
  if (!failures) std::puts("catalog tests passed");
  return failures ? 1 : 0;
}
