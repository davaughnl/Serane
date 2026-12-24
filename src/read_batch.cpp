#include "read_batch.hpp"
#include "path_policy.hpp"
#include "web.hpp"

namespace ax {
bool ReadBatch::schedule(size_t index, const std::string& name, const json::Value& input, const ToolContext& context) {
  if (jobs_.size() >= width - 1 || jobs_.count(index)) return false;  // caller runs the first read
  std::string path;
  FileStamp stamp;
  if (name == "read_file") {
    path = tool_path(context, name, input);
    if (path.empty() || sensitive_path(path, context.cwd, false, "", false)) return false;
    stamp = stamp_of(path);
    if (stamp.size < 0 || stamp.size > (16 << 20)) return false;
  } else if (name != "search" && !is_web_tool(name)) return false;
  try {
    auto future = std::async(std::launch::async, [name, input, cwd = context.cwd, cancel = context.cancel] {
      if (cancel && cancel->load()) return ToolResult{"Read cancelled", true};
      return run_tool(name, input, ToolContext{cwd, cancel});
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
  if (!job.path.empty() && stamp_of(job.path) != job.stamp)
    return ToolResult{"File changed during the batch. Read it again.", true};
  return result;
}
}
