// The event bus, and how notes are fitted into the budget of one batch of tool results.
#include "events.hpp"
#include "notes.hpp"

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace ax;

namespace {

void check(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

const std::string kSuffix(NoteBudget::kSuffix);

// Writes down what the handlers it subscribes were given.
struct Recorder {
  EventBus bus;
  std::vector<std::string> seen;
  std::vector<uint64_t> causes;

  void watch(EventKind kind, const std::string& label, bool keep_cause = false) {
    bus.subscribe(kind, [this, label, keep_cause](const Event& e) {
      seen.push_back(label + e.path);
      if (keep_cause) causes.push_back(e.cause);
    });
  }
};

void bus_order_seq_and_cause() {
  Recorder log;
  log.watch(EventKind::FileChanged, "a:", true);
  log.watch(EventKind::FileChanged, "b:");
  log.watch(EventKind::ReadStale, "stale:");
  EventBus& bus = log.bus;
  const auto changed = [&](const char* path) { return bus.publish({EventKind::FileChanged, path}); };

  const uint64_t first = changed("/x");
  check(first == 1 && log.causes.back() == 0, "seq starts at 1; no call, no cause");
  const uint64_t call = bus.begin_call("bash");
  changed("/y");
  bus.publish({EventKind::ReadStale, "/z"});
  check(log.causes.back() == call, "events during a call name it as cause");
  bus.end_call();
  changed("/w");
  check(log.causes.back() == 0, "cause ends with the call");

  const std::vector<std::string> expected = {"a:/x", "b:/x", "a:/y", "b:/y", "stale:/z", "a:/w", "b:/w"};
  check(log.seen == expected, "handlers run in subscription order, per kind");
  check(bus.count(EventKind::FileChanged) == 3 && bus.count(EventKind::ToolCall) == 1, "counts per kind");
  check(bus.last_seq() == 5, "seq increases for every event");

  Event own{EventKind::FileChanged, "/v"};
  own.cause = 42;
  bus.begin_call("process");
  bus.publish(own);
  check(log.causes.back() == 42, "an event that names its cause keeps it");
}

void bus_cycle_is_bounded() {
  EventBus bus;
  int handled = 0;
  bus.subscribe(EventKind::FileChanged, [&](const Event& e) {
    ++handled;
    bus.publish({EventKind::FileChanged, e.path});
  });
  bus.publish({EventKind::FileChanged, "/loop"});
  check(handled == 8, "a handler that publishes its own kind stops at the depth limit");
  check(bus.count(EventKind::FileChanged) == 9, "the event past the limit is still counted");
}

void sink_fits_in_order() {
  NoteSink sink;
  const auto skip = [&](const char* text) { sink.add(NoteKind::CheckSkip, text, "skip:zig"); };
  sink.add(NoteKind::Changes, "[serane] 1 file changed: a.txt");
  sink.add(NoteKind::CheckError, "a.json: parse error");
  sink.add(NoteKind::Info, "");
  skip("x.zig: unsupported");
  skip("y.zig: unsupported");
  check(sink.notes().size() == 3, "empty notes and repeated keys are dropped");
  check(sink.take(1000, NoteBudget::kSuffix) == "[serane] 1 file changed: a.txt\na.json: parse error\nx.zig: unsupported",
        "fitting notes keep the order added");
  check(sink.empty(), "take empties the sink");
  skip("x.zig: unsupported");
  check(!sink.empty(), "keys are forgotten after take");
}

void sink_over_budget_keeps_errors() {
  NoteSink sink;
  const std::string error = "broken.json: line 3: expected ',' or '}'";
  sink.add(NoteKind::Changes, "[serane] 300 files changed: " + std::string(3000, 'c'));
  sink.add(NoteKind::CheckError, error);
  const std::string out = sink.take(1000, NoteBudget::kSuffix);
  const size_t at = out.find(error);
  check(out.size() <= 1000, "never over budget");
  check(at != std::string::npos, "the syntax error survives an overflow that used to drop it");
  check(out.find("[serane] 300 files") < at, "kept notes stay in the order added");
  check(out.ends_with(kSuffix), "a cut batch says so");
}

// One note over budget is cut as before: its start, then the suffix.
void sink_clips_a_single_note() {
  NoteSink sink;
  const auto clipped = [&](const std::string& note, size_t budget) {
    sink.add(NoteKind::Changes, note);
    return sink.take(budget, NoteBudget::kSuffix);
  };
  const std::string zs(500, 'z');
  check(clipped(zs, 200) == std::string(200 - kSuffix.size(), 'z') + kSuffix, "single note clip");
  check(clipped(zs, 10) == kSuffix.substr(0, 10), "tiny budget: only the suffix fits");

  // UTF-8 is never split.
  std::string accents;
  for (int i = 0; i < 300; ++i) accents += "\xC3\xA9";
  check(clipped(accents, kSuffix.size() + 101).size() == kSuffix.size() + 100, "clip stops before a continuation byte");
}

void budget_reserves_for_checks() {
  const auto others = NoteBudget::kBatch - NoteBudget::kCheckReserve;
  NoteBudget budget;
  check(budget.available(true) == NoteBudget::kBatch && budget.available(false) == others,
        "other notes leave the check reserve");
  NoteSink sink;
  const auto spend = [&](NoteKind kind, const std::string& note, bool is_check) {
    sink.add(kind, note);
    return budget.spend(sink, is_check);
  };
  check(spend(NoteKind::Changes, std::string(9000, 'c'), false).size() == others, "non-check notes stop at the reserve");
  check(budget.available(false) == 0 && budget.available(true) == NoteBudget::kCheckReserve, "the reserve is left");
  check(spend(NoteKind::Changes, "more", false).empty() && sink.empty(), "nothing more fits; the sink is emptied anyway");
  const std::string checks = spend(NoteKind::CheckError, std::string(3000, 'e'), true);
  check(checks.size() == NoteBudget::kCheckReserve && budget.remaining() == 0, "checks use the reserve");
  budget.reset();
  check(budget.remaining() == NoteBudget::kBatch, "reset starts a new batch");
}

}  // namespace

int main() {
  try {
    for (auto* test : {bus_order_seq_and_cause, bus_cycle_is_bounded, sink_fits_in_order, sink_over_budget_keeps_errors,
                       sink_clips_a_single_note, budget_reserves_for_checks})
      test();
    std::cout << "all event tests passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
  }
}
