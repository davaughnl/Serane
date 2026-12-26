// Wire formats are independent of the service that hosts a model.
#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ax {

enum class Api { AnthropicMessages, OpenAIResponses, OpenAICompletions };

struct ApiInfo {
  Api api;
  std::string_view name;  // as configuration writes it
  std::string_view path;  // appended to the provider's base URL
};

inline constexpr ApiInfo kApis[] = {
    {Api::AnthropicMessages, "anthropic-messages", "/v1/messages"},
    {Api::OpenAIResponses, "openai-responses", "/responses"},
    {Api::OpenAICompletions, "openai-completions", "/chat/completions"},
};

// Empty strings for a value outside the enum.
inline ApiInfo api_info(Api api) {
  for (const ApiInfo& info : kApis)
    if (info.api == api) return info;
  return {api, {}, {}};
}

inline std::string_view api_name(Api api) { return api_info(api).name; }
inline std::string_view request_path(Api api) { return api_info(api).path; }

inline bool parse_api(std::string_view name, Api& api) {
  for (const ApiInfo& info : kApis)
    if (info.name == name) return api = info.api, true;
  return false;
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
