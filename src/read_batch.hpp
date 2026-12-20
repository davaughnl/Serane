#pragma once
#include <future>
#include <map>
#include <optional>
#include "tools.hpp"
#include "workspace.hpp"

namespace ax {
// Only reads and workspace searches run on workers. Results are consumed in call order.
class ReadBatch {
 public:
  static constexpr size_t width = 4;
  bool empty() const { return jobs_.empty(); }
  bool schedule(size_t index, const std::string& name, const json::Value& input, const ToolContext& context);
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
