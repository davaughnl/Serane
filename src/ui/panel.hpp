// Side panels: what sits beside the conversation, such as the conversations sidebar and the review of
// git changes. The view lays them out, gives them keys while one has focus, and passes on mouse events
// inside them. A new panel is a subclass, added to the view's list in View::View.
#pragma once
#include <string>

#include "axtui/font.hpp"
#include "axtui/input.hpp"
#include "axtui/node.hpp"
#include "axtui/theme.hpp"
#include "ui/backend.hpp"

namespace ax::ui {

enum class Side { Left, Right };

// What every panel can use. The theme and font belong to the view, and change under it.
struct PanelContext {
  Backend& backend;
  const axtui::Theme& theme;
  const std::unique_ptr<axtui::Font>& font;
};

class Panel {
 public:
  explicit Panel(PanelContext ctx) : ctx_(ctx) {}
  virtual ~Panel() = default;
  Panel(const Panel&) = delete;
  Panel& operator=(const Panel&) = delete;

  virtual Side side() const = 0;
  virtual std::string title() const = 0;
  // A view command that shows or hides it, such as "/changes", and the key that does, such as 'g' for ctrl-g.
  virtual std::string command() const = 0;
  virtual char shortcut() const = 0;
  // How wide it would like to be, in pixels, out of `total`.
  virtual float width(float total) const = 0;

  // Whether something moves, so it wants another frame soon.
  virtual bool paint(axtui::Paint& p, axtui::Rect r, bool focused, double now) = 0;
  // While it has focus. False if it doesn't use the key, and the prompt should have it.
  virtual bool key(const axtui::Event& e) = 0;
  // A mouse event inside it, in screen pixels. `r` is where it was painted.
  virtual void mouse(const axtui::Event& e, axtui::Rect r) = 0;
  // It was opened, or something it shows may have changed.
  virtual void shown() { ctx_.backend.reload(); }
  // Keys it uses while focused, for the footer.
  virtual std::string hint() const = 0;

  bool open = false;

 protected:
  const axtui::Theme& t() const { return ctx_.theme; }
  axtui::Font& font() const { return *ctx_.font; }
  Backend& backend() const { return ctx_.backend; }

  // The panel's frame: its background and edge, and a title bar with a block of `accent`. Returns where its
  // body goes.
  axtui::Rect frame(axtui::Paint& p, axtui::Rect r, const std::string& title, const std::string& detail, axtui::Color accent,
                    bool focused) const;

  PanelContext ctx_;
};

// Keeps `selected` in view in a list of `count` rows, `rows` of them showing from `first`.
void keep_in_view(size_t selected, size_t count, size_t rows, size_t& first);

}  // namespace ax::ui
