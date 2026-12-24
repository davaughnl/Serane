#include "ui/panel.hpp"

#include <algorithm>
#include <cmath>

#include "ui/blocks.hpp"

using namespace axtui;

namespace ax::ui {

Rect Panel::frame(Paint& p, Rect r, const std::string& title, const std::string& detail, Color accent, bool focused) const {
  const float ch = font().advance(), lh = font().line_height();
  p.canvas.rect(r, t().panel);
  // The edge towards the conversation: a hairline, or a bar of the accent while it has focus.
  const float edge = focused ? std::max(2.f, std::round(ch * 0.25f)) : 1;
  const float ex = side() == Side::Left ? r.x + r.w - edge : r.x;
  p.canvas.rect({ex, r.y, edge, r.h}, focused ? accent : t().line);

  const float top = std::round(r.y + lh * 0.6f), size = std::max(4.f, std::round(ch * 0.9f));
  const float x = std::round(r.x + ch * 1.5f);
  blocks::block(p.canvas, x, std::round(top + (lh - size) / 2), size, accent);
  Node head = row({axtui::text(title, focused ? t().strong : t().fg, true), spacer(), axtui::text(detail, t().faint).clip()})
                  .gap(ch * 1.5f);
  const float w = std::max(ch, r.w - (x - r.x) - size - ch * 3);
  layout(head, font(), w);
  axtui::paint(head, p, x + size + ch, top);
  const float body = std::round(top + lh * 1.8f);
  return {r.x, body, r.w - edge, std::max(0.f, r.bottom() - body)};
}

void keep_in_view(size_t selected, size_t count, size_t rows, size_t& first) {
  if (rows == 0 || count <= rows) {
    first = 0;
    return;
  }
  if (selected < first) first = selected;
  if (selected >= first + rows) first = selected - rows + 1;
  first = std::min(first, count - rows);
}

}  // namespace ax::ui
