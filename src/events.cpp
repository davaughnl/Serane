#include "events.hpp"

namespace ax {
namespace {
constexpr int kMaxDepth = 8;
}

uint64_t EventBus::publish(Event event) {
  event.seq = ++seq_;
  if (!event.cause && event.kind != EventKind::ToolCall) event.cause = cause_;
  const auto kind = static_cast<size_t>(event.kind);
  ++counts_[kind];
  // Past the depth limit an event is still counted, but a handler cycle stops.
  if (depth_ < kMaxDepth) {
    ++depth_;
    for (const Handler& handle : handlers_[kind]) handle(event);
    --depth_;
  }
  return event.seq;
}

void EventBus::subscribe(EventKind kind, Handler handler) {
  handlers_[static_cast<size_t>(kind)].push_back(std::move(handler));
}

uint64_t EventBus::begin_call(const std::string& tool) {
  cause_ = 0;  // the call's own event has no cause
  return cause_ = publish({EventKind::ToolCall, "", tool});
}

}  // namespace ax
