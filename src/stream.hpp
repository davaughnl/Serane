// Rebuilds a Messages API response from its SSE events.
// Every content block is kept exactly as the API sent it (thinking blocks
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
};

struct StreamCallbacks {
  std::function<void(const json::Value& block)> on_block_start;
  // kind is "text" or "thinking"
  std::function<void(std::string_view kind, std::string_view text)> on_delta;
  std::function<void(const json::Value& block)> on_block_stop;
};

class StreamAccumulator {
 public:
  explicit StreamAccumulator(StreamCallbacks cb) : cb_(std::move(cb)) {}

  void handle(std::string_view event, std::string_view data);

  std::vector<json::Value> blocks;
  std::map<size_t, std::string> input_errors;  // tool_use index -> parse error
  std::string stop_reason;
  Usage usage;
  std::string error_type, error_message;  // from an SSE `error` event
  bool got_content = false;
  bool done = false;

 private:
  json::Value* block(size_t i);

  StreamCallbacks cb_;
  std::vector<std::string> partial_json_;
};

}  // namespace ax
