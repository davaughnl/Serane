// Reviewing git changes: the files changed since the last commit, and the diff of the one chosen.
// ↑↓ choose a file, page up and down scroll its diff. It reads again after each turn.
#pragma once
#include "ui/panel.hpp"

namespace ax::ui {

class ChangesPanel : public Panel {
 public:
  using Panel::Panel;
  Side side() const override { return Side::Right; }
  std::string title() const override { return "changes"; }
  std::string command() const override { return "/changes"; }
  char shortcut() const override { return 'g'; }
  float width(float total) const override;
  bool paint(axtui::Paint& p, axtui::Rect r, bool focused, double now) override;
  bool key(const axtui::Event& e) override;
  void mouse(const axtui::Event& e, axtui::Rect r) override;
  std::string hint() const override { return "↑↓ file   pgup pgdn scroll   esc back"; }

 private:
  void select(size_t i);
  void scroll_diff(long lines);
  void paint_files(axtui::Paint& p, axtui::Rect r, bool focused);
  void paint_diff(axtui::Paint& p, axtui::Rect r);
  void number(const FileDiff& d);  // the new file's line numbers, for the gutter
  axtui::Color status_color(char status) const;

  std::shared_ptr<const GitChanges> changes_;
  std::shared_ptr<const FileDiff> diff_, numbered_;
  std::string path_;  // of the selected file, kept when the list is read again
  std::vector<int> numbers_;  // per diff line, 0 for none
  size_t selected_ = 0, first_ = 0, file_rows_ = 1;
  bool follow_ = true;  // the list scrolls to the chosen file, unless the wheel moved it
  long top_ = 0, diff_rows_ = 1;  // the diff's first line shown, and how many show
  axtui::Rect files_at_{}, diff_at_{};
};

}  // namespace ax::ui
