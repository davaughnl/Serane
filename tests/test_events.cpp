#include "events.hpp"
#include "notes.hpp"

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace ax;

static void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
static bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

static void bus_order_seq_and_cause() {
  EventBus bus;
  std::vector<std::string> seen;
  std::vector<uint64_t> causes;
  bus.subscribe(EventKind::FileChanged, [&](const Event& e) { seen.push_back("a:" + e.path); causes.push_back(e.cause); });
  bus.subscribe(EventKind::FileChanged, [&](const Event& e) { seen.push_back("b:" + e.path); });
  bus.subscribe(EventKind::ReadStale, [&](const Event& e) { seen.push_back("stale:" + e.path); });

  const uint64_t first = bus.publish({EventKind::FileChanged, "/x"});
  check(first == 1 && causes.back() == 0, "seq starts at 1; no call, no cause");
  const uint64_t call = bus.begin_call("bash");
  bus.publish({EventKind::FileChanged, "/y"});
  bus.publish({EventKind::ReadStale, "/z"});
  check(causes.back() == call, "events during a call name it as cause");
  bus.end_call();
  bus.publish({EventKind::FileChanged, "/w"});
  check(causes.back() == 0, "cause ends with the call");
  check((seen == std::vector<std::string>{"a:/x", "b:/x", "a:/y", "b:/y", "stale:/z", "a:/w", "b:/w"}),
        "handlers run in subscription order, per kind");
  check(bus.count(EventKind::FileChanged) == 3 && bus.count(EventKind::ToolCall) == 1, "counts per kind");
  check(bus.last_seq() == 5, "seq increases for every event");

  Event explicit_cause{EventKind::FileChanged, "/v"};
  explicit_cause.cause = 42;
  bus.begin_call("process");
  bus.publish(explicit_cause);
  check(causes.back() == 42, "an event that names its cause keeps it");
}

static void bus_cycle_is_bounded() {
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

static void sink_fits_in_order() {
  NoteSink sink;
  sink.add(NoteKind::Changes, "[pikachu] 1 file changed: a.txt");
  sink.add(NoteKind::CheckError, "a.json: parse error");
  sink.add(NoteKind::Info, "");
  sink.add(NoteKind::CheckSkip, "x.zig: unsupported", "skip:zig");
  sink.add(NoteKind::CheckSkip, "y.zig: unsupported", "skip:zig");
  check(sink.notes().size() == 3, "empty notes and repeated keys are dropped");
  const std::string out = sink.take(1000, NoteBudget::kSuffix);
  check(out == "[pikachu] 1 file changed: a.txt\na.json: parse error\nx.zig: unsupported", "fitting notes keep the order added");
  check(sink.empty(), "take empties the sink");
  sink.add(NoteKind::CheckSkip, "x.zig: unsupported", "skip:zig");
  check(!sink.empty(), "keys are forgotten after take");
}

static void sink_over_budget_keeps_errors() {
  NoteSink sink;
  const std::string changes = "[pikachu] 300 files changed: " + std::string(3000, 'c');
  const std::string error = "broken.json: line 3: expected ',' or '}'";
  sink.add(NoteKind::Changes, changes);
  sink.add(NoteKind::CheckError, error);
  const size_t budget = 1000;
  const std::string out = sink.take(budget, NoteBudget::kSuffix);
  check(out.size() <= budget, "never over budget");
  check(has(out, error), "the syntax error survives an overflow that used to drop it");
  check(out.find("[pikachu] 300 files") < out.find(error), "kept notes stay in the order added");
  check(out.ends_with(NoteBudget::kSuffix), "a cut batch says so");

  // One note over budget is cut as before: its start, then the suffix.
  sink.add(NoteKind::Changes, std::string(500, 'z'));
  const std::string one = sink.take(200, NoteBudget::kSuffix);
  check(one == std::string(200 - NoteBudget::kSuffix.size(), 'z') + std::string(NoteBudget::kSuffix), "single note clip");

  sink.add(NoteKind::Changes, std::string(500, 'z'));
  check(sink.take(10, NoteBudget::kSuffix) == std::string(NoteBudget::kSuffix.substr(0, 10)), "tiny budget: only the suffix fits");

  // UTF-8 is never split.
  std::string accents;
  for (int i = 0; i < 300; ++i) accents += "\xC3\xA9";
  sink.add(NoteKind::Changes, accents);
  const std::string utf8 = sink.take(NoteBudget::kSuffix.size() + 101, NoteBudget::kSuffix);
  check(utf8.size() == NoteBudget::kSuffix.size() + 100, "clip stops before a continuation byte");
}

static void budget_reserves_for_checks() {
  NoteBudget budget;
  check(budget.available(true) == NoteBudget::kBatch && budget.available(false) == NoteBudget::kBatch - NoteBudget::kCheckReserve,
        "other notes leave the check reserve");
  NoteSink sink;
  sink.add(NoteKind::Changes, std::string(9000, 'c'));
  const std::string first = budget.spend(sink, false);
  check(first.size() == NoteBudget::kBatch - NoteBudget::kCheckReserve, "non-check notes stop at the reserve");
  check(budget.available(false) == 0 && budget.available(true) == NoteBudget::kCheckReserve, "the reserve is left");
  sink.add(NoteKind::Changes, "more");
  check(budget.spend(sink, false).empty() && sink.empty(), "nothing more fits; the sink is emptied anyway");
  sink.add(NoteKind::CheckError, std::string(3000, 'e'));
  const std::string checks = budget.spend(sink, true);
  check(checks.size() == NoteBudget::kCheckReserve && budget.remaining() == 0, "checks use the reserve");
  budget.reset();
  check(budget.remaining() == NoteBudget::kBatch, "reset starts a new batch");
}

int main() {
  try {
    bus_order_seq_and_cause();
    bus_cycle_is_bounded();
    sink_fits_in_order();
    sink_over_budget_keeps_errors();
    budget_reserves_for_checks();
    std::cout << "all event tests passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
  }
}
