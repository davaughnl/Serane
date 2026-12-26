// Only tools that change nothing, on paths that need no approval, run on workers.
#include "read_batch.hpp"

#include "path_policy.hpp"
#include "web.hpp"

namespace ax {

namespace {

constexpr long long kMaxFile = 16 << 20;  // larger ones are left to the caller

// For read_file: the file to watch, if it may be read without asking and isn't too large.
bool watchable(const json::Value& input, const ToolContext& context, std::string& path, FileStamp& stamp) {
  path = tool_path(context, "read_file", input);
  if (path.empty() || sensitive_path(path, context.cwd, false, "", false)) return false;
  stamp = stamp_of(path);
  return stamp.size >= 0 && stamp.size <= kMaxFile;
}

ToolResult read_on_worker(const std::string& name, const json::Value& input, const std::string& cwd,
                          const std::atomic<bool>* cancel) {
  if (cancel && cancel->load()) return ToolResult{"Read cancelled", true};
  return run_tool(name, input, ToolContext{cwd, cancel});
}

}  // namespace

bool ReadBatch::schedule(size_t index, const std::string& name, const json::Value& input, const ToolContext& context) {
  if (jobs_.size() >= width - 1 || jobs_.count(index)) return false;  // the caller runs the first read
  Job job;
  if (name == "read_file") {
    if (!watchable(input, context, job.path, job.stamp)) return false;
  } else if (name != "search" && !is_web_tool(name)) {
    return false;
  }
  try {
    job.result = std::async(std::launch::async, read_on_worker, name, input, context.cwd, context.cancel);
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
