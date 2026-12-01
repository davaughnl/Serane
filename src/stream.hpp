// Rebuilds a Messages API or Responses API reply from its SSE events. Either way the
// result is Messages-style content blocks. From the Messages API, every content block is kept exactly as the API sent it (thinking blocks
// with their signatures included) so history can be replayed unchanged.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "json.hpp"

namespace ax {

struct Usage {
  int64_t input = 0, output = 0, cache_read = 0, cache_write = 0;
  Usage& operator+=(const Usage& o) {
    input += o.input, output += o.output, cache_read += o.cache_read, cache_write += o.cache_write;
    return *this;
  }
};

struct StreamCallbacks {
  std::function<void(const json::Value& block)> on_block_start;
  // kind is "text" or "thinking"
  std::function<void(std::string_view kind, std::string_view text)> on_delta;
  std::function<void(const json::Value& block)> on_block_stop;
};

class StreamAccumulator {
 public:
  explicit StreamAccumulator(StreamCallbacks cb, bool responses = false) : cb_(std::move(cb)), responses_(responses) {}

  void handle(std::string_view event, std::string_view data);

  std::vector<json::Value> blocks;
  json::Array items;  // Responses API: the output items, to send back as they are
  std::map<size_t, std::string> input_errors;  // tool_use index -> parse error
  std::string stop_reason;
  Usage usage;
  Usage compaction_usage;  // spent on writing summaries; billed too, but not part of `usage`
  std::string error_type, error_message;  // from an SSE `error` event
  bool got_content = false;
  bool done = false;

 private:
  json::Value* block(size_t i);
  void handle_responses(const std::string& type, const json::Value& ev);
  void finish_responses(const json::Value& response);

  StreamCallbacks cb_;
  bool responses_;
  std::map<size_t, json::Value> done_items_;  // by output_index
  std::map<size_t, bool> shown_;              // items that have started -> whether any of their text was shown
  std::vector<std::string> partial_json_;
};

}  // namespace ax
