// The Responses API (OpenAI, xAI, Vercel AI Gateway, OpenCode). History is kept in the Messages
// shape used everywhere else. Assistant messages also keep the API's own output items, which are
// sent back as they came. Requests are stateless: the whole history goes with each one.
#pragma once

#include <set>
#include <string>
#include <string_view>

#include "json.hpp"

namespace ax {

struct ResponsesRequest {
  std::string model;
  std::string effort;     // "default" leaves reasoning settings out
  std::string cache_key;  // "" to leave it out
  bool summarize = false;  // ask for a summary of the conversation instead of a reply
  bool custom_tools = false;  // send freeform tools as custom tools (see freeform_parameter)
  bool lite = false;          // ModelInfo::responses_lite: the tools go in tools_item(), not the body
  bool summaries = false;     // ask for summaries of the reasoning, to show the user
  std::string verbosity;      // "" to leave text.verbosity out
  json::Object extra;  // more top-level fields, such as prompt_cache_options
};

// Whether the instructions go first in the input, as a developer message, instead of in `instructions`.
// OpenAI bills top-level instructions at the full rate on every request from GPT-6.2 on, while the start
// of the input is cached. Other providers keep `instructions`, which they all accept.
bool instructions_in_input(const std::string& model);
json::Value developer_item(const std::string& text);

// A freeform tool takes one long text, such as a patch or a script. Where the API has custom tools, the model
// writes that text raw instead of as an escaped string inside JSON, which costs fewer output tokens. In
// history it is a tool_use like any other, whose input has the text under this parameter. "" for other tools.
std::string_view freeform_parameter(std::string_view tool);

// The request without its input: {..., so the caller can add the input list. Leaves the instructions out
// if instructions_in_input(), when the input has to start with developer_item(instructions).
json::Value responses_body(const ResponsesRequest& req, const std::string& instructions, const json::Value& tools);
// For a lite request: the input item that offers the tools, which goes first, before the instructions. Null when
// the request isn't lite or there are no tools.
json::Value tools_item(const ResponsesRequest& req, const json::Value& tools);

// Writes a conversation's messages as one request's input items, in order.
class InputWriter {
 public:
  // `model` is the one being called: another model's encrypted reasoning is left out, since it may not be
  // readable. Calls are written as custom or function calls to match how the request offers the tool.
  InputWriter(std::string model, bool custom_tools) : model_(std::move(model)), custom_tools_(custom_tools) {}
  void append(const json::Value& message, json::Array& out);

 private:
  void append_reply(const json::Value& message, json::Array& out);
  void append_sent(const json::Value& content, json::Array& out);
  void append_reasoning(const json::Value& item, bool same_model, json::Array& out);
  void append_item(const json::Value& item, bool same_model, json::Array& out);
  json::Value result_item(const json::Value& result, json::Array& images) const;
  json::Value call_item(const json::Value& item);
  static json::Value as_function_call(const json::Value& item, const std::string& free);
  static json::Value as_custom_call(const json::Value& item, const std::string& free);
  std::string model_;
  bool custom_tools_;
  std::set<std::string> custom_calls_;  // call ids written as custom tool calls, whose outputs must match
};
// The item that asks for the summary.
json::Value summary_request();

}  // namespace ax
