// Only tools that change nothing, on paths that need no approval, run on workers.
#include "read_batch.hpp"

#include "path_policy.hpp"
#include "web.hpp"

namespace ax {

bool ReadBatch::schedule(size_t index, const std::string& name, const json::Value& input, const ToolContext& context) {
  if (jobs_.size() >= width - 1 || jobs_.count(index)) return false;  // the caller runs the first read
  Job job;
  if (name == "read_file") {
    job.path = tool_path(context, name, input);
    if (job.path.empty() || sensitive_path(job.path, context.cwd, false, "", false)) return false;
    job.stamp = stamp_of(job.path);
    if (job.stamp.size < 0 || job.stamp.size > (16 << 20)) return false;
  } else if (name != "search" && !is_web_tool(name)) {
    return false;
  }
  try {
    job.result = std::async(std::launch::async, [name, input, cwd = context.cwd, cancel = context.cancel] {
      if (cancel && cancel->load()) return ToolResult{"Read cancelled", true};
      return run_tool(name, input, ToolContext{cwd, cancel});
    });
  } catch (const std::system_error&) {
    return false;  // no thread available: read serially
  }
  jobs_.emplace(index, std::move(job));
  return true;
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

}  // namespace ax
