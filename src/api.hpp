// Wire formats are independent of the service that hosts a model.
#pragma once

#include <string>
#include <string_view>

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
};

}  // namespace ax
