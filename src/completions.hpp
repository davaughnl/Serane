// OpenAI Chat Completions, shared by providers and compatible local servers.
#pragma once

#include "api.hpp"
#include "json.hpp"

namespace ax {

struct CompletionsRequest {
  std::string model, effort;
  int max_tokens = 64000;
  bool reasoning = false, images = false, summarize = false;
  CompletionsOptions compat;
};

// Converts the canonical history and tools. Unsupported user images raise invalid_argument. Tool images degrade to text.
json::Value completions_body(const CompletionsRequest& req, const std::string& instructions,
                             const json::Value& tools, const json::Array& history, size_t count);

}  // namespace ax
