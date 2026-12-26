#include "wakes.hpp"

#include <poll.h>

#include "expect.hpp"

using namespace ax;
using expect::has;
using expect::ok;
using json::Object;
using json::Value;

namespace {

// A hub on a clock the test moves.
struct Fake {
  int64_t ms = 1000000;
  WakeHub hub{[this] { return ms; }};

  ToolResult call(Object in, bool files = true, const char* why = "") {
    return hub.handle(Value(std::move(in)), files, why);
  }
  bool refused(Object in) { return call(std::move(in)).is_error; }
  bool readable() {
    pollfd p{hub.fd(), POLLIN, 0};
    return poll(&p, 1, 0) > 0;
  }
  // Moves the clock, lets the hub notice, and takes what fired.
  std::string after(int64_t passed) {
    ms += passed;
    hub.timeout_ms();
    return hub.take_fired();
  }
};

void bad_triggers_are_refused() {
  Fake f;
  const std::pair<const char*, Object> bad[] = {{"no trigger", {}},
                                                {"two triggers", {{"process", 1}, {"after_s", 5}}},
                                                {"output without process", {{"output", "x"}, {"after_s", 5}}},
                                                {"every_s below the minimum", {{"every_s", 10}}},
                                                {"a fraction", {{"after_s", 1.5}}},
                                                {"a string", {{"after_s", "5"}}}};
  for (const auto& [what, in] : bad) ok(f.refused(in), what);
  const ToolResult no_files = f.call({{"files", "*.c"}}, false, "no watcher here");
  ok(no_files.is_error && has(no_files.text, "no watcher here"), "file rules need a watcher, and say why");
}

void rules_are_numbered_listed_and_capped() {
  Fake f;
  const ToolResult first = f.call({{"after_s", 30}, {"note", "check the deploy"}});
  ok(!first.is_error && has(first.text, "Wake rule 1: in 30 s"), "a rule gets a number and says when");
  for (int n = 2; n <= WakeHub::kMaxRules; ++n) ok(!f.refused({{"after_s", 30}}), "rules up to the cap");
  ok(f.refused({{"after_s", 30}}), "one more than the cap is refused");
  ok(has(f.call({{"list", true}}).text, "1: in 30 s (check the deploy)"), "list shows rules and notes");
  ok(!f.refused({{"cancel", 1}}), "cancel");
  ok(f.refused({{"cancel", 1}}), "cancelling twice says there is no such rule");
  ok(f.hub.cancel_all() == WakeHub::kMaxRules - 1 && f.hub.empty(), "cancel_all");
}

void timers() {
  Fake f;
  f.call({{"after_s", 10}, {"note", "look again"}});
  f.call({{"every_s", 60}});
  ok(f.hub.timeout_ms() == 10000, "the timeout is the next deadline");
  f.ms += 9999;
  ok(f.hub.timeout_ms() == 1 && !f.hub.has_fired(), "not before it is due");
  f.ms += 1;
  ok(f.hub.timeout_ms() == 0 && f.hub.has_fired() && f.readable(), "due: fired and signalled");
  ok(has(f.hub.take_fired(), "- rule 1: the time came. Your note: look again"), "the note says why and what to do");
  ok(!f.readable() && f.hub.take_fired().empty(), "taking empties it");
  ok(f.hub.timeout_ms() == 50000, "after fires once; every remains");
  ok(has(f.after(50000 + 120000 + 5), "every 60 s"), "every fires");  // two beats missed
  ok(f.hub.timeout_ms() == 60000 - 5, "missed beats aren't made up");
}

void process_rules() {
  Fake f;
  f.call({{"process", 3}});
  f.call({{"process", 4}, {"output", "listening on"}});
  f.call({{"process", 5}, {"output", "ready"}});
  f.hub.process_output(4, "server listen");
  ok(!f.hub.has_fired(), "partial text doesn't match");
  f.hub.process_output(4, "ing on :8080\n");
  ok(has(f.hub.take_fired(), "process 4 printed \"listening on\""), "a match split across chunks is found");
  f.hub.process_exited(3, 1, "npm test");
  ok(has(f.hub.take_fired(), "process 3 (`npm test`) ended, exit 1"), "exit while idle wakes");
  f.hub.process_exited(5, 2, "server");
  ok(has(f.hub.take_fired(), "without printing \"ready\""), "ending before printing still wakes");
  ok(f.hub.empty(), "process rules fire once");
}

// An exit the model was told about during a turn is dropped; one it wasn't is delivered after the turn.
void exits_during_a_turn() {
  Fake f;
  f.call({{"process", 6}});
  f.call({{"process", 7}});
  f.hub.set_idle(false);
  f.hub.process_exited(6, 0, "a");
  f.hub.process_exited(7, 0, "b");
  ok(!f.hub.has_fired(), "nothing wakes during a turn");
  f.hub.set_idle(true, [](int id) { return id == 6; });
  const std::string fired = f.hub.take_fired();
  ok(has(fired, "process 7") && !has(fired, "process 6"), "only the exit the model wasn't told about wakes");
  ok(has(f.hub.take_notices(), "process 6"), "the dropped one is noted for the next turn");
}

void file_changes_wait_for_quiet() {
  Fake f;
  f.call({{"files", "src/*.py"}, {"note", "rerun the tests"}});
  f.hub.path_touched("docs/readme.md");
  ok(f.hub.timeout_ms() == -1, "other paths don't start the quiet period");
  f.hub.path_touched("src/a.py");
  ok(f.hub.timeout_ms() == WakeHub::kQuietMs, "a match starts the quiet period");
  f.ms += 1500;
  f.hub.path_touched("src/deep/b.py");  // * also matches /
  ok(f.hub.timeout_ms() == WakeHub::kQuietMs, "another change restarts it");
  const std::string fired = f.after(WakeHub::kQuietMs);
  ok(has(fired, "src/a.py, src/deep/b.py") && has(fired, "rerun the tests"), "one wake lists the changed files");
}

void file_changes_during_a_turn() {
  Fake f;
  f.call({{"files", "*.c"}});
  f.hub.set_idle(false);
  f.hub.path_touched("x.c");
  f.hub.set_idle(true);
  ok(f.hub.timeout_ms() == -1, "changes during a turn don't count");
  f.hub.path_touched("y.c");
  f.hub.set_idle(false);
  f.hub.set_idle(true);
  ok(f.hub.timeout_ms() == -1, "a turn starting takes over changes still in their quiet period");
}

void chain_limit() {
  Fake f;
  f.hub.set_max_chain(2);
  ok(f.hub.may_wake(), "may wake at first");
  f.hub.woke();
  f.hub.woke();
  ok(!f.hub.may_wake(), "paused after the limit");
  ok(f.hub.just_paused() && !f.hub.just_paused(), "and said once");
  f.hub.user_spoke();
  ok(f.hub.may_wake(), "the user's message resumes");
}

}  // namespace

int main() {
  return expect::run("wake", {{"bad triggers", bad_triggers_are_refused},
                              {"numbering and cap", rules_are_numbered_listed_and_capped},
                              {"timers", timers},
                              {"process rules", process_rules},
                              {"exits during a turn", exits_during_a_turn},
                              {"file quiet period", file_changes_wait_for_quiet},
                              {"files during a turn", file_changes_during_a_turn},
                              {"chain limit", chain_limit}});
}
