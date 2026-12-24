#include "wakes.hpp"

#include <poll.h>

#include <iostream>
#include <stdexcept>

using namespace ax;
using json::Object;
using json::Value;

static void check(bool ok, const std::string& message) { if (!ok) throw std::runtime_error(message); }
static bool has(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

struct Fake {
  int64_t ms = 1000000;
  WakeHub hub{[this] { return ms; }};
  ToolResult add(Object in, bool files = true) { return hub.handle(Value(std::move(in)), files, "no watcher here"); }
  bool readable() {
    pollfd p{hub.fd(), POLLIN, 0};
    return poll(&p, 1, 0) > 0;
  }
};

static void tool_validation() {
  Fake f;
  check(f.add({}).is_error, "no trigger is refused");
  check(f.add({{"process", 1}, {"after_s", 5}}).is_error, "two triggers are refused");
  check(f.add({{"output", "x"}, {"after_s", 5}}).is_error, "output needs process");
  check(f.add({{"every_s", 10}}).is_error, "every_s below the minimum is refused");
  check(f.add({{"after_s", 1.5}}).is_error, "fractions are refused");
  check(f.add({{"after_s", "5"}}).is_error, "strings are refused");
  const ToolResult no_files = f.add({{"files", "*.c"}}, false);
  check(no_files.is_error && has(no_files.text, "no watcher here"), "file rules are refused without a watcher, with why");
  const ToolResult ok = f.add({{"after_s", 30}, {"note", "check the deploy"}});
  check(!ok.is_error && has(ok.text, "Wake rule 1: in 30 s"), "a valid rule gets a number and says when");
  for (int i = 2; i <= WakeHub::kMaxRules; ++i) check(!f.add({{"after_s", 30}}).is_error, "rules up to the cap");
  check(f.add({{"after_s", 30}}).is_error, "the 17th rule is refused");
  const ToolResult listed = f.hub.handle(Value(Object{{"list", true}}), true, "");
  check(has(listed.text, "1: in 30 s (check the deploy)"), "list shows rules and notes");
  check(!f.hub.handle(Value(Object{{"cancel", 1}}), true, "").is_error, "cancel");
  check(f.hub.handle(Value(Object{{"cancel", 1}}), true, "").is_error, "cancelling twice says there is no such rule");
  check(f.hub.cancel_all() == WakeHub::kMaxRules - 1 && f.hub.empty(), "cancel_all");
}

static void timers() {
  Fake f;
  f.add({{"after_s", 10}, {"note", "look again"}});
  f.add({{"every_s", 60}});
  check(f.hub.timeout_ms() == 10000, "the timeout is the next deadline");
  f.ms += 9999;
  check(f.hub.timeout_ms() == 1 && !f.hub.has_fired(), "not before it is due");
  f.ms += 1;
  check(f.hub.timeout_ms() == 0 && f.hub.has_fired() && f.readable(), "due: fired and signalled");
  const std::string note = f.hub.take_fired();
  check(has(note, "- rule 1: the time came. Your note: look again"), "the note says why and what to do");
  check(!f.readable() && f.hub.take_fired().empty(), "taking empties it");
  check(f.hub.timeout_ms() == 50000, "after fires once; every remains");
  f.ms += 50000 + 120000 + 5;  // two beats missed
  f.hub.timeout_ms();
  check(f.hub.take_fired().find("every 60 s") != std::string::npos, "every fires");
  check(f.hub.timeout_ms() == 60000 - 5, "missed beats aren't made up");
}

static void processes() {
  Fake f;
  f.add({{"process", 3}});
  f.add({{"process", 4}, {"output", "listening on"}});
  f.add({{"process", 5}, {"output", "ready"}});
  f.hub.process_output(4, "server listen");
  check(!f.hub.has_fired(), "partial text doesn't match");
  f.hub.process_output(4, "ing on :8080\n");
  check(has(f.hub.take_fired(), "process 4 printed \"listening on\""), "a match split across chunks is found");
  f.hub.process_exited(3, 1, "npm test");
  check(has(f.hub.take_fired(), "process 3 (`npm test`) ended, exit 1"), "exit while idle wakes");
  f.hub.process_exited(5, 2, "server");
  check(has(f.hub.take_fired(), "without printing \"ready\""), "a process that ends before printing still wakes");
  check(f.hub.empty(), "process rules fire once");

  // During a turn: an exit the model was told about is dropped, one it wasn't is delivered after the turn.
  f.add({{"process", 6}});
  f.add({{"process", 7}});
  f.hub.set_idle(false);
  f.hub.process_exited(6, 0, "a");
  f.hub.process_exited(7, 0, "b");
  check(!f.hub.has_fired(), "nothing wakes during a turn");
  f.hub.set_idle(true, [](int id) { return id == 6; });
  const std::string fired = f.hub.take_fired();
  check(has(fired, "process 7") && !has(fired, "process 6"), "only the exit the model wasn't told about wakes");
  check(has(f.hub.take_notices(), "process 6"), "the dropped one is noted for the next turn");
}

static void files() {
  Fake f;
  f.add({{"files", "src/*.py"}, {"note", "rerun the tests"}});
  f.hub.path_touched("docs/readme.md");
  check(f.hub.timeout_ms() == -1, "other paths don't start the quiet period");
  f.hub.path_touched("src/a.py");
  check(f.hub.timeout_ms() == WakeHub::kQuietMs, "a match starts the quiet period");
  f.ms += 1500;
  f.hub.path_touched("src/deep/b.py");  // * also matches /
  check(f.hub.timeout_ms() == WakeHub::kQuietMs, "another change restarts it");
  f.ms += WakeHub::kQuietMs;
  f.hub.timeout_ms();
  const std::string note = f.hub.take_fired();
  check(has(note, "src/a.py, src/deep/b.py") && has(note, "rerun the tests"), "one wake lists the changed files");

  f.add({{"files", "*.c"}});
  f.hub.set_idle(false);
  f.hub.path_touched("x.c");
  f.hub.set_idle(true);
  check(f.hub.timeout_ms() == -1, "changes during a turn don't count");
  f.hub.path_touched("y.c");
  f.hub.set_idle(false);
  f.hub.set_idle(true);
  check(f.hub.timeout_ms() == -1, "a turn starting takes over changes still in their quiet period");
}

static void chain_limit() {
  Fake f;
  f.hub.set_max_chain(2);
  check(f.hub.may_wake(), "may wake at first");
  f.hub.woke();
  f.hub.woke();
  check(!f.hub.may_wake() && f.hub.just_paused() && !f.hub.just_paused(), "paused after the limit, said once");
  f.hub.user_spoke();
  check(f.hub.may_wake(), "the user's message resumes");
}

int main() {
  try {
    tool_validation();
    timers();
    processes();
    files();
    chain_limit();
    std::cout << "all wake tests passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
  }
}
