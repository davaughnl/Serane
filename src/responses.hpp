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
  json::Object extra;  // more top-level fields, such as prompt_cache_options
};

// Whether the instructions go first in the input, as a developer message, instead of in `instructions`.
// OpenAI bills top-level instructions at the full rate on every request from GPT-6.2 on, while the start
// of the input is cached. Other providers keep `instructions`, which they all accept.
bool instructions_in_input(const std::string& model);
json::Value developer_item(const std::string& text);

// The request without its input: {..., so the caller can add the input list. Leaves the instructions out
// if instructions_in_input(), when the input has to start with developer_item(instructions).
json::Value responses_body(const ResponsesRequest& req, const std::string& instructions, const json::Value& tools);
// Adds a message's input items to `out`. `model` is the one being called: another
// model's encrypted reasoning is left out, since it may not be readable.
void append_input_items(const json::Value& message, const std::string& model, json::Array& out);
// The item that asks for the summary.
json::Value summary_request();

}  // namespace ax
