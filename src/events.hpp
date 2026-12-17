// What pikachu observes in the workspace, as typed events (SPEC.md, "Event bus").
// Observers (the read ledger, the change observer, process news) publish; handlers turn events into
// evidence and notes. Later sources (a file watcher) and delivery points (waking an idle agent) plug in
// here instead of into the agent loop.
//
// Synchronous and single-threaded: publish() runs every handler before it returns, on the caller's
// thread. Background threads don't publish; the agent thread drains their queues at boundaries.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ax {

enum class EventKind : uint8_t {
  ToolCall,         // a tool call starts: text is the tool's name; the events it leads to name it as cause
  FileWritten,      // the model's write_file / edit_file changed path
  FileChanged,      // path was created or modified while a call ran (or in the background)
  FileDeleted,      // path was deleted while a call ran
  ReadStale,        // path, which the model read, changed outside its tools
  TrackingProblem,  // changes couldn't be tracked: text says why
  ProcessEnded,     // a background process ended or exited: text is what to tell the model
  Verification,     // a build or test command's findings were parsed
  CheckResult,      // a syntax check finished for path
  Wake,             // wake rules fired and start a turn: text is what fired
  kCount
};
const char* event_kind_name(EventKind kind);

struct Event {
  EventKind kind = EventKind::ToolCall;
  std::string path;  // absolute, when the event is about a file
  std::string text;
  int code = 0;          // kind-specific: an exit code, a CheckStatus
  uint64_t seq = 0;      // set by publish(): increasing, never 0
  uint64_t cause = 0;    // the ToolCall event this one came from, 0 if none
};

class EventBus {
 public:
  using Handler = std::function<void(const Event&)>;
  // Assigns seq, and cause from the current tool call unless the event names one, then runs the
  // handlers for its kind in the order they subscribed. Returns seq.
  uint64_t publish(Event event);
  void subscribe(EventKind kind, Handler handler);
  // Events published from now until end_call() name this tool call as their cause.
  uint64_t begin_call(const std::string& tool);
  void end_call() { cause_ = 0; }
  uint64_t last_seq() const { return seq_; }
  uint64_t count(EventKind kind) const { return counts_[static_cast<size_t>(kind)]; }

 private:
  std::vector<Handler> handlers_[static_cast<size_t>(EventKind::kCount)];
  uint64_t counts_[static_cast<size_t>(EventKind::kCount)] = {};
  uint64_t seq_ = 0, cause_ = 0;
  int depth_ = 0;  // a handler that publishes: bounded, so a cycle can't recurse forever
};

}  // namespace ax
