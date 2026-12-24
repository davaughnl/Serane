#include "events.hpp"

namespace ax {
namespace {
constexpr int kMaxDepth = 8;
}

const char* event_kind_name(EventKind kind) {
  switch (kind) {
    case EventKind::ToolCall: return "tool_call";
    case EventKind::FileWritten: return "file_written";
    case EventKind::FileChanged: return "file_changed";
    case EventKind::FileDeleted: return "file_deleted";
    case EventKind::ReadStale: return "read_stale";
    case EventKind::TrackingProblem: return "tracking_problem";
    case EventKind::ProcessEnded: return "process_ended";
    case EventKind::Verification: return "verification";
    case EventKind::CheckResult: return "check_result";
    case EventKind::Wake: return "wake";
    case EventKind::kCount: break;
  }
  return "unknown";
}

uint64_t EventBus::publish(Event event) {
  event.seq = ++seq_;
  if (!event.cause && event.kind != EventKind::ToolCall) event.cause = cause_;
  const auto index = static_cast<size_t>(event.kind);
  ++counts_[index];
  if (depth_ >= kMaxDepth) return event.seq;  // recorded, but a handler cycle stops here
  ++depth_;
  for (const Handler& handler : handlers_[index]) handler(event);
  --depth_;
  return event.seq;
}

void EventBus::subscribe(EventKind kind, Handler handler) {
  handlers_[static_cast<size_t>(kind)].push_back(std::move(handler));
}

uint64_t EventBus::begin_call(const std::string& tool) {
  cause_ = 0;
  cause_ = publish({EventKind::ToolCall, "", tool});
  return cause_;
}

}  // namespace ax
