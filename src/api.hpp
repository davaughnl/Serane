// Wire formats are independent of the service that hosts a model.
#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ax {

enum class Api { AnthropicMessages, OpenAIResponses, OpenAICompletions };

inline std::string_view api_name(Api api) {
  switch (api) {
    case Api::AnthropicMessages: return "anthropic-messages";
    case Api::OpenAIResponses: return "openai-responses";
    case Api::OpenAICompletions: return "openai-completions";
  }
  return {};
}

inline bool parse_api(std::string_view name, Api& api) {
  for (Api candidate : {Api::AnthropicMessages, Api::OpenAIResponses, Api::OpenAICompletions})
    if (name == api_name(candidate)) { api = candidate; return true; }
  return false;
}

inline std::string_view request_path(Api api) {
  switch (api) {
    case Api::AnthropicMessages: return "/v1/messages";
    case Api::OpenAIResponses: return "/responses";
    case Api::OpenAICompletions: return "/chat/completions";
  }
  return {};
}

struct CompletionsOptions {
  std::string max_tokens_field = "max_tokens";
  std::string system_role = "system";
  bool stream_usage = true;
  bool reasoning_effort = false;
  bool reasoning_replay = false;  // replay reasoning_content alongside tool calls, as DeepSeek requires
  // Effort levels the service names differently, such as {"medium", "high"} where it has no medium.
  std::vector<std::pair<std::string, std::string>> effort_aliases;
};

// What an anthropic-messages request may carry. Anthropic's own API takes all of it; other services that
// speak the protocol may reject or ignore some of it, so a configured provider can turn each part off.
struct MessagesOptions {
  bool cache_control = true;  // top-level automatic prompt caching
  bool thinking = true;       // thinking: adaptive
  bool effort = true;         // output_config.effort
  bool fallbacks = false;     // server-side refusal fallbacks, a beta only Anthropic's API offers
};

}  // namespace ax
