// The Responses API (OpenAI, xAI, Vercel AI Gateway, OpenCode). History is kept in the Messages
// shape used everywhere else. Assistant messages also keep the API's own output items, which are
// sent back as they came. Requests are stateless: the whole history goes with each one.
#pragma once

#include <string>

#include "json.hpp"

namespace ax {

struct ResponsesRequest {
  std::string model;
  std::string effort;     // "default" leaves reasoning settings out
  std::string cache_key;  // "" to leave it out
  bool show_thinking = true;
  bool summarize = false;  // ask for a summary of the conversation instead of a reply
};

// The request without its input: {..., so the caller can add the input list.
json::Value responses_body(const ResponsesRequest& req, const std::string& instructions, const json::Value& tools);
// Adds a message's input items to `out`. `model` is the one being called: another
// model's encrypted reasoning is left out, since it may not be readable.
void append_input_items(const json::Value& message, const std::string& model, json::Array& out);
// The item that asks for the summary.
json::Value summary_request();

}  // namespace ax
