// Catalog prices: what a request costs at list prices, and the models that have no price.
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

#include "catalog.hpp"
#include "stream.hpp"

using namespace ax;

static void check(bool ok, const std::string& message) {
  if (!ok) throw std::runtime_error(message);
}

static double cost_of(const std::string& provider, const std::string& model, const Usage& u, bool long_writes = false) {
  const auto cost = request_cost(model_info(provider, model), u, long_writes);
  check(cost.has_value(), provider + " " + model + " has no price");
  return *cost;
}

static void same(double got, double want, const std::string& what) {
  check(std::fabs(got - want) < 1e-12, what + ": " + std::to_string(got) + ", want " + std::to_string(want));
}

// The largest request of a real run with gpt-5.6-luna: 4,505 uncached input, 93,312 cached and 2,808 output tokens.
static void luna_request() {
  Usage u;
  u.input = 4505, u.cache_read = 93312, u.output = 2808;
  same(cost_of("chatgpt", "gpt-5.6-luna", u), (4505 * 0.2 + 93312 * 0.02 + 2808 * 1.2) / 1e6, "a real request");
  same(cost_of("openai", "openai/gpt-5.6-luna", u), (4505 * 0.2 + 93312 * 0.02 + 2808 * 1.2) / 1e6,
       "a vendor prefix and the API provider");
}

static void long_prompts() {
  Usage under;
  under.input = 200000, under.cache_read = 50000;  // a 250,000-token prompt
  same(cost_of("chatgpt", "gpt-5.6-luna", under), (200000 * 0.2 + 50000 * 0.02) / 1e6, "under 272K");
  Usage over;
  over.input = 200000, over.cache_read = 100000, over.output = 1000;  // a 300,000-token prompt: 2x input, 1.5x output
  same(cost_of("chatgpt", "gpt-5.6-luna", over), ((200000 * 0.2 + 100000 * 0.02) * 2 + 1000 * 1.2 * 1.5) / 1e6, "over 272K");
  Usage haiku;
  haiku.input = 50000, haiku.cache_read = 60000, haiku.output = 1000;  // a 110,000-token prompt: 5x everything
  same(cost_of("anthropic", "claude-haiku-5-5", haiku), ((50000 * 0.1 + 60000 * 0.01) * 5 + 1000 * 0.5 * 5) / 1e6,
       "Haiku over 100K");
  Usage small_haiku;
  small_haiku.input = 50000, small_haiku.cache_read = 30000, small_haiku.output = 1000;  // an 80,000-token prompt
  same(cost_of("anthropic", "claude-haiku-5-5", small_haiku), (50000 * 0.1 + 30000 * 0.01 + 1000 * 0.5) / 1e6,
       "Haiku under 100K");
}

static void claude() {
  Usage u;
  u.input = 1000, u.cache_write = 1000, u.output = 1000;
  // Opus 5.5 is $4 input and $20 output; cache writes are 1.25x for 5 minutes and 2x for an hour.
  same(cost_of("anthropic", "anthropic/claude-opus-5.5-20261101", u), (1000 * 4 + 1000 * 4 * 1.25 + 1000 * 20) / 1e6,
       "5-minute writes");
  same(cost_of("anthropic", "claude-opus-5-5", u, true), (1000 * 4 + 1000 * 4 * 2 + 1000 * 20) / 1e6, "hour writes");
}

// A request's share of the gpt-6.3-astra run: cached input is 0.05x here, and a 12-hour write costs 2.5x.
static void astra_request() {
  Usage u;
  u.input = 2000, u.cache_read = 16000, u.output = 300;
  same(cost_of("chatgpt", "gpt-6.3-astra", u), (2000 * 8 + 16000 * 0.4 + 300 * 40) / 1e6, "astra request");
  Usage w;
  w.input = 1000, w.cache_write = 1000;
  same(cost_of("chatgpt", "gpt-6.3-astra", w, true), (1000 * 8 + 1000 * 8 * 2.5) / 1e6, "astra 12-hour writes");
}

static void unpriced() {
  Usage u;
  u.input = 1000, u.output = 1000;
  check(!request_cost(model_info("chatgpt", "gpt-5.4-nano"), u, false).has_value(), "gpt-5.4 has no price in the catalog");
  check(!request_cost(model_info("openrouter", "gpt-5.6-luna"), u, false).has_value(),
        "another provider's prices are unknown");
  check(!request_cost(model_info("vercel", "anthropic/claude-opus-5.5"), u, false).has_value(),
        "the gateway's prices are unknown");
  check(!request_cost(model_info("anthropic", "claude-unlisted-9"), u, false).has_value(), "an unlisted Claude has no price");
}

int main() {
  try {
    luna_request();
    long_prompts();
    claude();
    astra_request();
    unpriced();
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << "\n";
    return 1;
  }
  std::cout << "catalog tests passed\n";
  return 0;
}
