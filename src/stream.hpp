// Rebuilds a Messages API or Responses API reply from its SSE events. Either way the
// result is Messages-style content blocks. From the Messages API, every content block is kept exactly as the API sent it (thinking blocks
// with their signatures included) so history can be replayed unchanged.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "json.hpp"
#include "api.hpp"

namespace ax {

struct Usage {
  int64_t input = 0, output = 0, cache_read = 0, cache_write = 0;
  int64_t reasoning = 0;  // the part of `output` spent thinking, where the API says; already in `output`
  Usage& operator+=(const Usage& o) {
    input += o.input, output += o.output, cache_read += o.cache_read, cache_write += o.cache_write;
    reasoning += o.reasoning;
    return *this;
  }
};

struct StreamCallbacks {
  std::function<void(const json::Value& block)> on_block_start;
  // kind is "text" or "thinking"
  std::function<void(std::string_view kind, std::string_view text)> on_delta;
  std::function<void(const json::Value& block)> on_block_stop;
  // More of a tool call's input, as the model writes it: JSON, or for a freeform tool its raw text.
  std::function<void(size_t block, const std::string& tool, bool raw, std::string_view text)> on_input;
  bool reasoning_summaries = false;  // they were asked for; others are left out of on_delta
};

class StreamAccumulator {
 public:
  explicit StreamAccumulator(StreamCallbacks cb, Api api = Api::AnthropicMessages) : cb_(std::move(cb)), api_(api) {}

  void handle(std::string_view event, std::string_view data);
  // A clean HTTP end can complete Chat Completions after finish_reason, even without a [DONE] marker.
  void finish();

  std::vector<json::Value> blocks;
  json::Array items;  // Responses API: the output items, to send back as they are
  std::map<size_t, std::string> input_errors;  // tool_use index -> parse error
  std::string stop_reason;
  Usage usage;
  double completion_seconds = 0;  // server-reported generation time, when supplied
  Usage compaction_usage;  // spent on writing summaries; billed too, but not part of `usage`
  std::string error_type, error_message;  // from an SSE `error` event
  bool got_content = false;
  bool done = false;

 private:
  json::Value* block(size_t i);
  void invalid(std::string message);
  void response_item(size_t index, const json::Value& item);
  std::set<size_t> open_blocks_;
  std::map<size_t, std::string> emitted_, item_ids_;
  void handle_responses(const std::string& type, const json::Value& ev);
  void finish_responses(const json::Value& response);
  void handle_completions(const json::Value& event);
  void finish_completions();
  size_t completion_block(const char* kind);
  void tool_input(size_t index, const std::string& tool, bool raw, const std::string& text);
  void completion_text(const char* kind, const std::string& text);

  StreamCallbacks cb_;
  Api api_;
  bool completion_terminal_ = false;
  std::map<std::string, size_t> completion_text_blocks_;
  std::map<size_t, size_t> completion_calls_;  // tool-call index -> canonical block index
  std::set<size_t> completion_closed_;
  std::map<size_t, json::Value> done_items_;  // by output_index
  std::map<size_t, std::string> call_names_;  // Responses calls being written, by output_index
  std::set<size_t> started_items_;  // Responses output indices with a block start
  std::vector<std::string> partial_json_;
};

}  // namespace ax
