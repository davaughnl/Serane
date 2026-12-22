// The line above the prompt about a new version of pikachu, and its buttons.
#include <cmath>

#include "axtui/text.hpp"
#include "ui/blocks.hpp"
#include "ui/view.hpp"

using namespace axtui;

namespace ax::ui {

using Phase = UpdateState::Phase;

bool View::update_shown() const {
  if (update_.phase == Phase::None || !approval_.empty() || choices_) return false;
  if (update_.phase == Phase::Available && running_) return false;  // it can wait until the turn ends
  return update_ != update_dismissed_;
}

void View::start_update() {
  update_dismissed_ = {};
  backend_.install_update();
}

bool View::update_click(const std::string& id) {
  if (id == "update:install") start_update();
  else if (id == "update:dismiss") update_dismissed_ = update_;
  else return false;
  return true;
}

Node View::update_bar() const {
  const float ch = font_->advance(), lh = font_->line_height();
  const std::string* under = hit(bottom_, mouse_x_ - view_.x + ch, mouse_y_ - bottom_y_);  // as last drawn
  const std::string hovered = under ? *under : "";
  const Color brand = blocks::brand(t_);
  auto button = [&](const char* label, const char* id, bool primary) {
    const bool on = hovered == id;
    const Color back = primary ? (on ? mix(brand, t_.fg, 0.25f) : brand) : mix(t_.bg, t_.fg, on ? 0.2f : 0.1f);
    return col({axtui::text(label, primary ? t_.bg : t_.fg, primary)}).pad(ch, std::round(lh * 0.1f)).fill(back, ch * 0.5f)
        .width(ch * static_cast<float>(text_cols(label) + 2)).id(id);
  };
  const Color tone = update_.phase == Phase::Failed ? t_.amber : update_.phase == Phase::Installed ? t_.green
                     : update_.phase == Phase::Available ? t_.strong : t_.muted;
  std::vector<Node> parts{axtui::text(visible(describe(update_)), tone).clip().grow()};
  if (update_.phase == Phase::Available) parts.push_back(button("Install now", "update:install", true));
  if (update_.phase == Phase::Failed) parts.push_back(button("Try again", "update:install", true));
  if (!update_.busy()) parts.push_back(button(update_.phase == Phase::Available ? "Later" : "Dismiss", "update:dismiss", false));
  return row(std::move(parts)).gap(ch).pad(ch, 0).center();
}

}  // namespace ax::ui
