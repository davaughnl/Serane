// What gx knows about each provider's models that changes how requests are built: how the prompt cache is
// asked for and how long it lasts, what it costs, whether effort can change without restarting it, and the
// context window. Unknown models get safe defaults: caching as the provider does it for every model, no
// warming, and a window learned from errors.
#pragma once

#include <cstdint>
#include <string>

namespace ax {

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

struct ModelInfo {
  CacheInfo cache;
  // Effort can change during a conversation without restarting the prompt cache: Anthropic's per-message
  // effort, or OpenAI's configuration_update items.
  bool effort_updates = false;
  int64_t context_window = 0;  // tokens; 0 if unknown
};

ModelInfo model_info(const std::string& provider, const std::string& model);

}  // namespace ax
