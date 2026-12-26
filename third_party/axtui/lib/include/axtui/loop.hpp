// The event loop. It sleeps until there is input, a wake() or a frame to draw.
#pragma once
#include <string>

#include "axtui/canvas.hpp"
#include "axtui/terminal.hpp"

namespace axtui {

class App {
 public:
  virtual ~App() = default;
  // Called first, and whenever the window or its cell size changes.
  virtual void resized(const TermSize& size, Terminal& term) = 0;
  virtual void event(const Event& e, double now) = 0;
  // Draws everything. Returns the seconds until the next frame, or a negative number to
  // wait for input, so nothing runs while the screen is still.
  virtual double frame(Canvas& c, double now) = 0;
  virtual bool finished() const = 0;
  virtual void caret(float& x, float& y) const { x = y = 0; }
};

struct LoopOptions {
  int fps = 60;  // at most, up to 120. Fewer over SSH
  // For games: Event::release and Event::Type::Focus, in terminals with the kitty
  // keyboard protocol. Terminal::held_keys() says whether they're available.
  bool held_keys = false;
  bool track_theme = false;  // query terminal colors at startup and every two seconds
};

// Runs until the app finishes or the terminal goes away. Returns why it couldn't start, or "".
std::string run(App& app, LoopOptions options = {});
// Draws another frame soon. Can be called from any thread.
void wake();

}  // namespace axtui
