#include "ui/sidebar.hpp"

#include <algorithm>
#include <cmath>
#include <ctime>

#include "axtui/text.hpp"
#include "ui/blocks.hpp"

using namespace axtui;

namespace ax::ui {

namespace {
std::string ago(std::time_t when) {
  const long s = static_cast<long>(std::difftime(std::time(nullptr), when));
  if (s < 60) return "now";
  if (s < 3600) return std::to_string(s / 60) + "m";
  if (s < 86400) return std::to_string(s / 3600) + "h";
  if (s < 86400 * 30) return std::to_string(s / 86400) + "d";
  return std::to_string(s / (86400 * 30)) + "mo";
}
}  // namespace

float Sidebar::width(float total) const {
  const float ch = font().advance();
  return std::round(std::clamp(total * 0.22f, ch * 26, ch * 36));
}

float Sidebar::row_h() const { return std::round(font().line_height() * 2.3f); }

size_t Sidebar::count() const { return 1 + (shown_ ? shown_->items.size() : 0); }

bool Sidebar::paint(Paint& p, Rect r, bool focused, double) {
  shown_ = backend().conversations();
  const float ch = font().advance(), lh = font().line_height();
  const std::string n = shown_ ? std::to_string(shown_->items.size()) : "…";
  body_ = frame(p, r, title(), n, blocks::brand(t()), focused);
  const float rh = row_h();
  rows_ = std::max<size_t>(1, static_cast<size_t>(body_.h / rh));
  selected_ = std::min(selected_, count() - 1);
  keep_in_view(selected_, count(), rows_, first_);

  p.canvas.push_clip(body_);
  const float x = body_.x + ch * 1.5f, w = body_.w - ch * 3;
  for (size_t i = first_; i < std::min(count(), first_ + rows_ + 1); ++i) {
    const float y = body_.y + (i - first_) * rh;
    if (focused && i == selected_) p.canvas.rect({body_.x + ch * 0.5f, y, body_.w - ch, rh - lh * 0.2f}, mix(t().panel, t().fg, 0.08f), ch * 0.4f);
    Node line;
    if (i == 0) {
      const bool fresh = shown_ && shown_->current.empty();
      line = col({rich({{"+ ", blocks::brand(t()), true}, {"new conversation", fresh ? t().strong : t().fg, fresh}}),
                  axtui::text(fresh ? "open now" : "start fresh", t().faint).clip()});
    } else {
      const Conversation& c = shown_->items[i - 1];
      const bool current = c.id == shown_->current;
      if (current) blocks::block(p.canvas, body_.x + ch * 0.5f, y + lh * 0.3f, std::max(4.f, std::round(ch * 0.6f)), blocks::brand(t()));
      Node title = axtui::text(visible(c.title.empty() ? c.id : c.title), current ? t().strong : t().fg, current).clip();
      line = col({row({std::move(title).grow(), axtui::text(ago(c.used), t().faint)}).gap(ch),
                  axtui::text(visible(c.detail), t().faint).clip()});
    }
    layout(line, font(), w);
    axtui::paint(line, p, x, std::round(y + lh * 0.1f));
  }
  if (shown_ && shown_->items.empty()) {
    Node none = axtui::text("nothing saved in this folder yet", t().faint);
    layout(none, font(), w);
    axtui::paint(none, p, x, body_.y + rh);
  }
  p.canvas.pop_clip();
  return false;
}

void Sidebar::activate(size_t row) {
  if (row == 0) return backend().submit("/clear");
  if (!shown_ || row - 1 >= shown_->items.size()) return;
  const Conversation& c = shown_->items[row - 1];
  if (c.id != shown_->current) backend().submit("/resume " + c.id);
}

bool Sidebar::key(const Event& e) {
  shown_ = backend().conversations();
  const size_t n = count();
  if (e.key == Key::Up || e.is_ctrl('p')) selected_ = (selected_ + n - 1) % n;
  else if (e.key == Key::Down || e.is_ctrl('n')) selected_ = (selected_ + 1) % n;
  else if (e.key == Key::PageUp) selected_ = selected_ > rows_ ? selected_ - rows_ : 0;
  else if (e.key == Key::PageDown) selected_ = std::min(n - 1, selected_ + rows_);
  else if (e.key == Key::Home) selected_ = 0;
  else if (e.key == Key::End) selected_ = n - 1;
  else if (e.key == Key::Enter) activate(selected_);
  else if (e.is_ctrl('r')) backend().reload();
  else return false;
  return true;
}

void Sidebar::mouse(const Event& e, Rect) {
  if (e.mouse == Event::Mouse::WheelUp || e.mouse == Event::Mouse::WheelDown) {
    const size_t n = count();
    if (e.mouse == Event::Mouse::WheelUp) first_ = first_ > 0 ? first_ - 1 : 0;
    else if (first_ + rows_ < n) ++first_;
    selected_ = std::clamp(selected_, first_, first_ + rows_ - 1);
    return;
  }
  if (e.mouse != Event::Mouse::Press || e.button != 0 || !body_.contains(e.x, e.y)) return;
  const size_t row = first_ + static_cast<size_t>((e.y - body_.y) / row_h());
  if (row >= count()) return;
  selected_ = row;
  activate(row);
}

}  // namespace ax::ui
