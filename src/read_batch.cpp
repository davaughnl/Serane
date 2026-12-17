#include "read_batch.hpp"
#include "path_policy.hpp"

namespace ax {
bool ReadBatch::schedule(size_t index, const json::Value& input, const ToolContext& context) {
  if (jobs_.size() >= width - 1 || jobs_.count(index)) return false;  // caller runs the first read
  const auto path = tool_path(context, "read_file", input);
  if (path.empty() || sensitive_path(path, context.cwd, false, "", false)) return false;
  const auto stamp = stamp_of(path);
  if (stamp.size < 0 || stamp.size > (16 << 20)) return false;
  try {
    auto future = std::async(std::launch::async, [input, cwd = context.cwd, cancel = context.cancel] {
      if (cancel && cancel->load()) return ToolResult{"Read cancelled", true};
      return run_tool("read_file", input, ToolContext{cwd, cancel});
    });
    jobs_.emplace(index, Job{path, stamp, std::move(future)});
    return true;
  } catch (const std::system_error&) {
    return false;  // use the ordinary serial path if threads are unavailable
  }
}

std::optional<ToolResult> ReadBatch::take(size_t index) {
  auto entry = jobs_.extract(index);
  if (!entry) return {};
  Job& job = entry.mapped();
  auto result = job.result.get();
  if (stamp_of(job.path) != job.stamp)
    return ToolResult{"File changed during the batch. Read it again.", true};
  return result;
}
}
