// What pikachu knows about each provider's models that changes how requests are built: how the prompt cache is
// asked for and how long it lasts, what it costs, whether effort can change without restarting it, and the
// context window. Unknown models get safe defaults: caching as the provider does it for every model, no
// warming, a window learned from errors, and no price, so no cost is logged.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace ax {

struct Usage;  // stream.hpp

struct CacheInfo {
  enum class Style {
    Anthropic,      // cache_control on the request (Messages API)
    OpenAIKey,      // prompt_cache_key; "long" is prompt_cache_retention: "24h" where long_value says so
    OpenAIOptions,  // OpenAI's GPT-5.6 and later: prompt_cache_options, a 30-minute default
    Vercel,         // AI Gateway: caching: "auto", x-session-affinity, cache_ttl
    OpenCode,       // x-opencode-session
  };
  Style style = Style::OpenAIKey;
  int short_ttl = 0, long_ttl = 0;  // seconds an entry lasts after its last use; 0 if unknown
  const char* long_value = "";     // what asking for the long lifetime sends; "" if it can't be asked for
  // In $ per million input tokens; 0 if unknown, which turns warming off. The rest are multiples of it.
  double input_price = 0;
  double read = 0.1, write = 1.25, long_write = 2;
};

// What a model costs: $ per million tokens as the provider lists it, 0 when unknown. Cache reads and writes are
// multiples of the input price (CacheInfo).
struct Price {
  double input = 0, output = 0;
  // A prompt (its input, cache reads and cache writes together) over long_over tokens pays long_input and
  // long_output times these prices, for the whole request. 0: no such rule.
  int64_t long_over = 0;
  double long_input = 1, long_output = 1;
};

struct ModelInfo {
  CacheInfo cache;
  // Effort can change during a conversation without restarting the prompt cache: Anthropic's per-message
  // effort, or OpenAI's configuration_update items.
  bool effort_updates = false;
  // The Responses API takes custom tools, so freeform tools can be written as raw text (OpenAI's GPT-5 on).
  bool custom_tools = false;
  // The request shape Codex uses for the model (its /models list says use_responses_lite): the tools go first
  // in the input as an additional_tools item, the model keeps its reasoning from every turn, and calls come
  // one per response. The model behaves best when asked the way it was tuned.
  bool responses_lite = false;
  const char* verbosity = "";  // text.verbosity to ask for; "" leaves it to the API
  int64_t context_window = 0;  // tokens; 0 if unknown
  Price price;
};

ModelInfo model_info(const std::string& provider, const std::string& model);

// What a request with these token counts costs at list prices, in $; nullopt when the price is unknown.
// long_writes: its cache writes were for the long lifetime (CacheInfo::long_write).
std::optional<double> request_cost(const ModelInfo& info, const Usage& usage, bool long_writes);

}  // namespace ax
