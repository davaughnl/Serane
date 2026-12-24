// The conversations sidebar: this folder's saved conversations, the open one marked. Choosing one
// continues it (/resume), and the first row starts a new one (/clear).
#pragma once
#include "ui/panel.hpp"

namespace ax::ui {

class Sidebar : public Panel {
 public:
  using Panel::Panel;
  Side side() const override { return Side::Left; }
  std::string title() const override { return "conversations"; }
  std::string command() const override { return "/sidebar"; }
  char shortcut() const override { return 'b'; }
  float width(float total) const override;
  bool paint(axtui::Paint& p, axtui::Rect r, bool focused, double now) override;
  bool key(const axtui::Event& e) override;
  void mouse(const axtui::Event& e, axtui::Rect r) override;
  std::string hint() const override { return "↑↓ move   enter open   esc back"; }

 private:
  size_t count() const;  // rows, with the one for a new conversation
  void activate(size_t row);
  float row_h() const;

  std::shared_ptr<const Conversations> shown_;  // as last painted
  size_t selected_ = 0, first_ = 0, rows_ = 1;
  axtui::Rect body_{};
};

}  // namespace ax::ui
