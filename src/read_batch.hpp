#pragma once
#include <future>
#include <map>
#include <optional>
#include "tools.hpp"
#include "workspace.hpp"

namespace ax {
// Only file I/O runs on workers. The agent consumes results in call order, after its normal checks.
class ReadBatch {
 public:
  static constexpr size_t width = 4;
  bool empty() const { return jobs_.empty(); }
  bool schedule(size_t index, const json::Value& input, const ToolContext& context);
  std::optional<ToolResult> take(size_t index);

 private:
  struct Job {
    std::string path;
    FileStamp stamp;
    std::future<ToolResult> result;
  };
  std::map<size_t, Job> jobs_;
};
}
