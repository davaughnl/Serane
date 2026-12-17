// The side panels beside the conversation: where they go, and which one has the keys.
#include <algorithm>
#include <cmath>

#include "ui/view.hpp"

using namespace axtui;

namespace ax::ui {

namespace {
constexpr int kMinConversationCols = 44;  // below this, panels that don't have focus give way
}

Panel* View::panel(const std::string& command) const {
  for (const auto& p : panels_)
    if (p->command() == command) return p.get();
  return nullptr;
}

bool View::panel_open(const std::string& command) const {
  const Panel* p = panel(command);
  return p && p->open;
}

bool View::panel_focused(const std::string& command) const {
  const Panel* p = panel(command);
  return p && p == focus_;
}

// Opens a panel with the keys; a second time, while it has them, closes it.
void View::toggle_panel(Panel& p) {
  if (p.open && focus_ == &p) {
    p.open = false;
    focus_ = nullptr;
  } else {
    if (!p.open) p.shown();
    p.open = true;
    focus_ = &p;
  }
  select_ = {};
}

void View::place_panels() {
  const float W = static_cast<float>(size_.width()), H = static_cast<float>(size_.height());
  const float ch = font_ ? font_->advance() : 8;
  std::vector<Panel*> open;
  for (const auto& p : panels_)
    if (p->open) open.push_back(p.get());
  auto used = [&] {
    float w = 0;
    for (Panel* p : open) w += p->width(W);
    return w;
  };
  // Too narrow for all of them: the ones without the keys give way, the oldest-listed first.
  while (open.size() > 1 && W - used() < kMinConversationCols * ch) {
    auto drop = std::find_if(open.begin(), open.end(), [&](Panel* p) { return p != focus_; });
    open.erase(drop == open.end() ? open.begin() : drop);
  }
  placed_.clear();
  float left = 0, right = W;
  for (Panel* p : open) {
    float w = std::min(p->width(W), W);
    if (W - w < kMinConversationCols * ch) w = W;  // a narrow window: it covers the conversation
    const float x = p->side() == Side::Left ? left : right - w;
    placed_.push_back({p, {std::round(x), 0, std::round(w), H}});
    if (w >= W) continue;
    (p->side() == Side::Left ? left : right) = p->side() == Side::Left ? left + w : right - w;
  }
  area_ = {left, 0, std::max(ch, right - left), H};
  if (focus_ && std::none_of(placed_.begin(), placed_.end(), [&](const auto& pl) { return pl.first == focus_; })) focus_ = nullptr;
}

bool View::paint_panels(Paint& p, double now) {
  bool moving = false;
  for (auto& [panel, r] : placed_) {
    p.canvas.push_clip(r);
    moving = panel->paint(p, r, panel == focus_, now) || moving;
    p.canvas.pop_clip();
  }
  return moving;
}

bool View::panel_key(const Event& e) {
  if (e.type != Event::Type::Key || e.release) return false;
  for (const auto& p : panels_)
    if (e.is_ctrl(p->shortcut())) return toggle_panel(*p), true;
  if (!focus_) return false;
  if (e.key == Key::Escape) {
    focus_ = nullptr;
    return true;
  }
  if (e.key == Key::Tab) {  // to the next open panel, then the prompt
    auto at = std::find_if(placed_.begin(), placed_.end(), [&](const auto& pl) { return pl.first == focus_; });
    focus_ = at == placed_.end() || at + 1 == placed_.end() ? nullptr : (at + 1)->first;
    return true;
  }
  if (focus_->key(e)) return true;
  focus_ = nullptr;  // typing goes to the prompt
  return false;
}

bool View::panel_mouse(const Event& e) {
  for (auto& [panel, r] : placed_) {
    if (!r.contains(e.x, e.y)) continue;
    if (e.mouse == Event::Mouse::Press) focus_ = panel;
    panel->mouse(e, r);
    return true;
  }
  if (e.mouse == Event::Mouse::Press) focus_ = nullptr;
  return false;
}

}  // namespace ax::ui
