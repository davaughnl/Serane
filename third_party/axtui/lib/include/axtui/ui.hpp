// The quickest way to make an app: a function that returns what's on the screen.
//
//   int main() {
//     int count = 0;
//     return axtui::run([&](axtui::Ui& ui) {
//       if (ui.pressed('q')) ui.quit();
//       return axtui::button(ui, "Clicked " + std::to_string(count), [&] { ++count; });
//     });
//   }
//
// The function runs after input and for every frame, so keep it quick, and keep state
// outside it or in ui.state(). What handlers such as on_click() refer to must still exist
// after the function returns: capture your app's state by reference, and locals by value.
#pragma once
#include <any>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "axtui/loop.hpp"
#include "axtui/node.hpp"
#include "axtui/theme.hpp"

namespace axtui {

struct RunOptions {
  std::string font;                 // the system's monospaced font if empty
  std::optional<Color> background;  // the terminal's own if not set
  bool motion = true;               // animate() jumps straight to its target if false
  bool ctrl_c_quits = true;
  LoopOptions loop;
};

class Ui : public Look {
 public:
  float width = 0, height = 0;  // of the window, in pixels
  double now = 0, dt = 0;       // seconds since the start, and since the last frame
  float mouse_x = -1e6f, mouse_y = -1e6f;
  bool mouse_down = false;
  float caret_x = 0, caret_y = 0;  // set these while drawing a text field, to place input method windows
  bool motion = true;
  bool held_keys = false;       // down() is exact. Otherwise it's a guess from repeated presses

  // Keys that no focused widget used. Each press is seen exactly once.
  bool pressed(char c) const { return event_ && event_->is(c) && !event_->ctrl && !event_->alt; }
  bool pressed(Key k) const { return event_ && event_->type == Event::Type::Key && event_->key == k; }
  bool pressed_ctrl(char c) const { return event_ && event_->is_ctrl(c); }
  const Event* event() const { return event_; }  // or null
  // For games. Use RunOptions::loop.held_keys, and keep drawing with next_frame().
  bool down(char c) const;
  bool down(Key k) const;

  void quit(int code = 0) { quit_ = true, code_ = code; }
  void copy(const std::string& text);
  void next_frame(double seconds = 0);  // draws again after this long, without input
  // Moves towards `target` and draws until it's there. It starts at its first target.
  float animate(const std::string& id, float target, float speed = 14);

  // Something kept between frames, made the first time it's used.
  template <class T>
  T& state(const std::string& id, T first = T()) {
    std::any& a = state_[id];
    if (!std::any_cast<T>(&a)) a = std::move(first);
    return *std::any_cast<T>(&a);
  }
  Scroll& scroll(const std::string& id) { return scrolls_[id]; }

  // Nodes with on_key() can be focused, with Tab or a click. The first one starts focused.
  bool focused(const std::string& id) const { return focus_ == id; }
  void focus(const std::string& id) { focus_ = id; }

  // Runs `f` before the next frame. The only function here that other threads can call,
  // and only until run() returns. A thread that can outlive it should keep its own results,
  // for the view to collect, and call wake().
  void post(std::function<void()> f);

 private:
  friend class Runtime;
  const Event* event_ = nullptr;
  std::unordered_map<std::string, std::any> state_;
  std::unordered_map<std::string, Scroll> scrolls_;
  struct Moving { float value; double at; };
  std::unordered_map<std::string, Moving> moving_;
  std::unordered_map<char32_t, double> down_;  // when it was last pressed. Other keys are negative
  std::string focus_, copied_;
  std::mutex mu_;
  std::vector<std::function<void()>> posted_;
  double next_ = -1;
  bool quit_ = false;
  int code_ = 0;
};

using AppView = std::function<Node(Ui&)>;

// Runs the app, and returns its exit code. If it can't start, it says why and returns 1.
int run(AppView view, RunOptions options = {});

// Connects a view to the loop. run() and Tester use it.
class Runtime : public App {
 public:
  Runtime(AppView view, RunOptions options);
  void resized(const TermSize& size, Terminal& term) override;
  void resize(const TermSize& size, std::optional<Color> background);
  void event(const Event& e, double now) override;
  double frame(Canvas& c, double now) override;
  bool finished() const override { return ui_.quit_; }
  void caret(float& x, float& y) const override;

  int code() const { return ui_.code_; }
  Ui& ui() { return ui_; }
  Node& tree() { return tree_; }
  Font& font() { return *font_; }

 private:
  void build(const Event* e);
  void build_once(const Event* e);
  void hover();
  bool use(const Event& e);
  bool mouse(const Event& e);

  AppView view_;
  RunOptions opt_;
  Ui ui_;
  Node tree_;
  TermSize size_;
  Terminal* term_ = nullptr;
  std::unique_ptr<Font> font_;
  std::vector<std::string> focusable_;
  std::string dragging_;
  double last_ = -1;
  bool stale_ = true;
};

}  // namespace axtui
