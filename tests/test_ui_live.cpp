// The pixel interface while a turn runs: progress, live output and notifications.
#include "ui_scene.hpp"

namespace {
// What shows while the model works, and goes once there is something better to show.
void live_progress() {
  Scene s;
  s.play(0.5);
  s.type("hi");
  CHECK(s.fake.typed == 2);
  s.view.user("speed up the build");
  s.view.turn_start();
  CHECK(s.view.doing() == "thinking");
  s.view.thinking("**Looking at the build**\n\nThe slow part seems to be linking, as every test program links the whole library again. "
                  "A shared precompiled header could help the compile step, but linking comes first, so I'll check how the "
                  "targets are declared and whether the tests can use one program between them.");
  s.play(0.2);
  s.shot("thinking");
  s.view.writing("writing CMakeLists.txt · 120 lines");
  CHECK(s.view.doing() == "writing CMakeLists.txt · 120 lines");
  s.shot("writing");
  s.view.tool_start({"1", "run", "cmake --build build", {}});
  CHECK(s.view.doing() == "running");
  for (int i = 1; i <= 40; ++i) s.view.tool_output("1", "[" + std::to_string(i) + "/80] Building CXX object\n");
  s.play(0.2);
  s.shot("live_output");
  std::string all = s.view.transcript();
  CHECK(all.find("[40/80]") != std::string::npos && all.find("[35/80]") != std::string::npos && all.find("[34/80]") == std::string::npos);
  s.view.tool_end("1", {false, 3.2, "done"});
  s.view.tool_output("1", "late\n");
  all = s.view.transcript();
  CHECK(all.find("[40/80]") == std::string::npos && all.find("late") == std::string::npos);
  s.view.text("It links once now.");
  s.view.note({{"14.2s · 3 requests · 41.2k in (97% cached) · 850 out · $0.042", Tone::Faint}});
  s.view.turn_end("");
  s.play(0.2);
  s.shot("summary");
}

void notifications() {
  Scene s;
  s.play(0.5);
  s.type("x");
  s.view.turn_start();
  s.play(1);
  s.view.turn_end("");
  CHECK(s.view.notified().empty());  // just typed something
  s.view.turn_start();
  s.play(11);
  s.view.turn_end("");
  CHECK(s.view.notified() == "Pikachu has finished");
  Event focus;
  focus.type = Event::Type::Focus;
  focus.focused = true;
  Scene f;
  f.view.event(focus, 0);
  f.view.turn_start();
  f.play(11);
  f.view.turn_end("");
  CHECK(f.view.notified().empty());  // looking at it
  focus.focused = false;
  f.view.event(focus, f.now);
  f.view.turn_start();
  f.view.tool_start({"1", "run", "make", {}});
  f.view.approve("1", "", {});
  CHECK(f.view.notified() == "Pikachu needs your approval");
}
}  // namespace

void live_tests() {
  live_progress();
  notifications();
}
