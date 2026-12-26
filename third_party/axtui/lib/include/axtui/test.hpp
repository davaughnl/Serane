// Runs a view without a terminal, with a clock of its own, so tests always give the same result.
#pragma once
#include <string>

#include "axtui/ui.hpp"

namespace axtui {

class Tester {
 public:
  explicit Tester(AppView view, TermSize size = {}, RunOptions options = {});
  void type(const std::string& text);
  void press(Key k, bool shift = false);
  bool click(const std::string& text);  // the first text that contains it. False if there's none
  void mouse(Event::Mouse type, float x, float y);
  void send(const Event& e);
  void play(double seconds);            // draws 60 frames a second
  bool idle();                          // draws once; true if it doesn't need another frame
  bool shows(const std::string& text);
  std::string text();                   // everything on the screen, including what's scrolled out of view
  bool save(const std::string& png);    // a screenshot
  bool finished() const { return app_.finished(); }
  Ui& ui() { return app_.ui(); }
  Runtime& app() { return app_; }
  const Canvas& canvas() const { return canvas_; }
  double now() const { return now_; }

 private:
  Runtime app_;
  Canvas canvas_;
  double now_ = 0;
};

}  // namespace axtui
