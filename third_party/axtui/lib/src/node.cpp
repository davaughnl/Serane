#include "axtui/node.hpp"

#include <cmath>

#include "axtui/text.hpp"

namespace axtui {

std::string Line::text() const {
  std::string s;
  for (const Span& sp : spans) s += sp.text;
  return s;
}

namespace {
void add(Line& l, std::string_view bytes, const Span& style, int cols) {
  if (l.spans.empty() || l.spans.back().bold != style.bold || l.spans.back().color.r != style.color.r ||
      l.spans.back().color.g != style.color.g || l.spans.back().color.b != style.color.b ||
      l.spans.back().color.a != style.color.a)
    l.spans.push_back({"", style.color, style.bold});
  l.spans.back().text += bytes;
  l.cols += cols;
}

struct Piece1 {
  std::string_view bytes;
  const Span* style;
  int cols;
};
}  // namespace

std::vector<Line> wrap(const std::vector<Span>& spans, int cols) {
  cols = std::max(2, cols);
  std::vector<Line> out(1);
  std::vector<Piece1> word;
  int word_cols = 0;
  auto flush = [&] {
    if (out.back().cols + word_cols > cols && out.back().cols > 0 && word_cols <= cols) {
      out.back().wrapped = true;
      out.emplace_back();
    }
    for (const Piece1& p : word) {
      if (out.back().cols + p.cols > cols) {
        out.back().wrapped = true;
        out.emplace_back();
      }
      add(out.back(), p.bytes, *p.style, p.cols);
    }
    word.clear();
    word_cols = 0;
  };
  for (const Span& sp : spans) {
    for (size_t i = 0; i < sp.text.size();) {
      Cluster c = next_cluster(sp.text, i);
      if (c.bytes == "\n") {
        flush();
        out.emplace_back();
      } else if (c.bytes == " ") {
        flush();
        if (out.back().cols < cols) add(out.back(), c.bytes, sp, 1);
        else {
          // Only this one space is left out. Any others start the next line, where they can be seen.
          out.back().wrapped = out.back().space = true;
          out.emplace_back();
        }
      } else {
        word.push_back({c.bytes, &sp, c.cols});
        word_cols += c.cols;
        if (c.cols == 2) flush();  // CJK text can break anywhere
      }
    }
  }
  flush();
  return out;
}

Line elide(const std::vector<Span>& spans, int cols) {
  int total = 0;
  for (const Span& s : spans) total += text_cols(s.text);
  Line l;
  const int room = total > cols ? std::max(0, cols - 1) : cols;
  for (const Span& s : spans)
    for (size_t i = 0; i < s.text.size();) {
      Cluster c = next_cluster(s.text, i);
      if (l.cols + c.cols > room) {
        if (cols > 0) add(l, "…", s, 1);
        return l;
      }
      add(l, c.bytes == "\n" ? " " : c.bytes, s, c.cols);
    }
  return l;
}

Node row(std::vector<Node> c) { Node n; n.kind = Node::Kind::Row; n.children = std::move(c); return n; }
Node col(std::vector<Node> c) { Node n; n.children = std::move(c); return n; }
Node rich(std::vector<Span> s) { Node n; n.kind = Node::Kind::Text; n.spans = std::move(s); return n; }
Node text(std::string s, Color c, bool bold) { return rich({{std::move(s), c, bold}}); }
Node layers(std::vector<Node> c) { Node n; n.kind = Node::Kind::Layers; n.children = std::move(c); return n; }
Node scroll(Scroll& s, Node child) {
  Node n;
  n.kind = Node::Kind::Scroll;
  n.scroll_ = &s;
  n.children.push_back(std::move(child));
  return n;
}
Node spacer() { return col({}).grow(); }
Node space(float h) { return col({}).height(h); }
Node custom(float w, float h, std::function<void(Paint&, Rect)> draw) {
  Node n;
  n.kind = Node::Kind::Custom;
  n.width_ = w;
  n.height_ = h;
  n.draw = std::move(draw);
  return n;
}

namespace {
// Sets n.rect's size, and its children's positions relative to n. If `fill` isn't
// negative, n has to be that tall.
void size(Node& n, Font& base, float room, float fill) {
  const float w = std::max(0.f, n.width_ >= 0 ? std::min(n.width_, room) : room);
  const float left = n.pad_x + n.pad_left;
  const float inner = std::max(0.f, w - left - n.pad_x);
  const float set = n.height_ >= 0 ? n.height_ : fill;
  const float inner_h = set >= 0 ? std::max(0.f, set - n.pad_y * 2) : -1;
  const float gaps = n.children.empty() ? 0 : n.gap_ * (n.children.size() - 1);
  float used = 0, tall = 0;
  switch (n.kind) {
    case Node::Kind::Text: {
      Font& f = base.scaled(n.scale_);
      const int cols = static_cast<int>(inner / f.advance() + 0.01f);
      if (n.one_line) n.lines = {elide(n.spans, cols)};
      else n.lines = wrap(n.spans, cols);
      int widest = 0;
      for (const Line& l : n.lines) widest = std::max(widest, l.cols);
      used = widest * f.advance();
      tall = n.lines.size() * f.line_height();
      break;
    }
    case Node::Kind::Custom:
      used = inner;
      break;
    case Node::Kind::Layers:
      for (Node& c : n.children) {
        size(c, base, inner, inner_h);
        c.rect.x = left;
        c.rect.y = n.pad_y;
        used = std::max(used, c.rect.w);
        tall = std::max(tall, c.rect.h);
      }
      break;
    case Node::Kind::Scroll: {
      double content = 0;
      for (Node& c : n.children) {
        size(c, base, inner, -1);
        content = n.content_ >= 0 ? n.content_ : c.rect.h;
        used = std::max(used, c.rect.w);
      }
      tall = static_cast<float>(std::min(content, 1e6));
      n.scroll_->fit(inner_h >= 0 ? inner_h : tall, content);
      for (Node& c : n.children) {
        c.rect.x = left;
        c.rect.y = n.pad_y + static_cast<float>(std::round(n.content_y - n.scroll_->y));
      }
      break;
    }
    case Node::Kind::Col: {
      float shares = 0, taken = gaps;
      for (Node& c : n.children) {
        if (c.grow_ > 0 && inner_h >= 0) {
          shares += c.grow_;
        } else {
          size(c, base, inner, -1);
          taken += c.rect.h;
        }
      }
      float y = n.pad_y;
      for (size_t i = 0; i < n.children.size(); ++i) {
        Node& c = n.children[i];
        if (c.grow_ > 0 && inner_h >= 0) {
          const float share = std::floor(std::max(0.f, inner_h - taken) * c.grow_ / shares);
          size(c, base, inner, share);
          c.rect.h = share;
        }
        if (i) y += n.gap_;
        c.rect.x = left;
        c.rect.y = y;
        y += c.rect.h;
        used = std::max(used, c.rect.w);
      }
      tall = y - n.pad_y;
      break;
    }
    case Node::Kind::Row: {
      const float child_h = n.center_ ? -1 : inner_h;
      float left_over = inner - gaps;
      float shares = 0;
      for (Node& c : n.children) {
        if (c.grow_ > 0) {
          shares += c.grow_;
        } else {
          size(c, base, std::max(0.f, left_over), child_h);
          left_over -= c.rect.w;
        }
      }
      left_over = std::max(0.f, left_over);
      float x = left;
      for (Node& c : n.children) {
        if (c.grow_ > 0) {
          const float share = std::floor(left_over * c.grow_ / shares);
          size(c, base, share, child_h);
          c.rect.w = share;
        }
        c.rect.x = x;
        c.rect.y = n.pad_y;
        x += c.rect.w + n.gap_;
        tall = std::max(tall, c.rect.h);
      }
      used = shares > 0 ? inner : x - left - (n.children.empty() ? 0 : n.gap_);
      if (n.center_)
        for (Node& c : n.children) c.rect.y += std::floor((std::max(tall, inner_h) - c.rect.h) / 2);
      break;
    }
  }
  if (n.align_ != Align::Start) {
    const float k = n.align_ == Align::End ? 1 : 0.5f;
    const float shift = std::floor(std::max(0.f, inner - used) * k);
    for (Node& c : n.children) c.rect.x += n.kind == Node::Kind::Row ? shift : std::floor(std::max(0.f, inner - c.rect.w) * k);
    used = inner;
  }
  n.rect.w = n.width_ >= 0 ? w : std::min(w, used + left + n.pad_x);
  n.rect.h = set >= 0 ? set : tall + n.pad_y * 2;
  // A box with a background is as wide as the room it has.
  if ((n.fill_ || n.border_) && n.kind == Node::Kind::Col && !n.hug_) n.rect.w = w;
}

void offset(Node& n, float x, float y) {
  n.rect.x += x;
  n.rect.y += y;
  for (Node& c : n.children) offset(c, n.rect.x, n.rect.y);
}

float line_x(const Node& n, const Line& l, const Font& f) {
  const float left = n.rect.x + n.pad_x + n.pad_left;
  if (n.align_ == Align::Start) return left;
  const float spare = std::max(0.f, n.rect.w - n.pad_x * 2 - n.pad_left - l.cols * f.advance());
  return left + std::floor(spare * (n.align_ == Align::End ? 1 : 0.5f));
}

// The columns of a line that are selected, as [first, last).
std::pair<int, int> selected_cols(const Line& l, float x, float y, float adv, float lh, const Selection& s) {
  float ax = s.x0, ay = s.y0, bx = s.x1, by = s.y1;
  // On one line, the direction is left to right; otherwise it is top to bottom.
  const bool same = std::floor((ay - y) / lh) == std::floor((by - y) / lh);
  if (same ? bx < ax : by < ay) std::swap(ax, bx), std::swap(ay, by);
  if (by < y || ay >= y + lh) return {0, 0};
  auto at = [&](float px) { return std::clamp(static_cast<int>(std::lround((px - x) / adv)), 0, l.cols); };
  return {ay >= y ? at(ax) : 0, by < y + lh ? at(bx) : l.cols};
}

template <class F>
void each_line(const Node& n, Font& font, float x, float y, F&& f) {
  if (!n.lines.empty()) {
    Font& own = font.scaled(n.scale_);
    for (size_t i = 0; i < n.lines.size(); ++i)
      f(n.lines[i], own, x + line_x(n, n.lines[i], own), y + n.rect.y + n.pad_y + i * own.line_height());
  }
  for (const Node& c : n.children) each_line(c, font, x, y, f);
}
}  // namespace

void Scroll::by(double dy) {
  target = std::clamp(target + dy, 0.0, limit());
  follow = target >= limit() - 1;
}

void Scroll::to(double at) { by(at - target); }

void Scroll::show(double top, double bottom) {
  if (top < target) to(top);
  else if (bottom > target + view) to(bottom - view);
}

void Scroll::fit(double v, double c) {
  view = v;
  content = c;
  if (sticky && follow) target = limit();
  target = std::clamp(target, 0.0, limit());
  y = std::clamp(y, 0.0, limit());
}

bool Scroll::step(double dt, bool motion) {
  y += (target - y) * (motion ? 1 - std::exp(-dt * 22) : 1);
  if (std::fabs(target - y) >= 0.5) return true;
  y = target;
  return false;
}

float layout(Node& n, Font& font, float width, float height) {
  size(n, font, width, height);
  n.rect.x = n.rect.y = 0;
  for (Node& c : n.children) offset(c, 0, 0);
  return n.rect.h;
}

void paint(const Node& n, Paint p, float x, float y) {
  Rect r{x + n.rect.x, y + n.rect.y, n.rect.w, n.rect.h};
  if (p.canvas.clipped_out({r.x - 64, r.y - 64, r.w + 128, r.h + 128})) return;
  if (n.fill_) p.canvas.rect(r, *n.fill_, n.radius_);
  if (n.hover_ && n.hovered) p.canvas.rect(r, *n.hover_, n.radius_);
  if (n.border_) p.canvas.border(r, *n.border_, n.radius_, std::max(1.f, std::round(p.font.size() / 16)));
  if (n.draw) n.draw(p, r);
  if (!n.lines.empty()) {
    Font& f = p.font.scaled(n.scale_);
    float ty = r.y + n.pad_y;
    for (const Line& l : n.lines) {
      float tx = x + line_x(n, l, f);
      if (!p.canvas.clipped_out({r.x, ty, std::max(1.f, r.w), f.line_height()}))
        for (const Span& s : l.spans) tx += f.draw(p.canvas, s.text, tx, ty, s.color, s.bold);
      ty += f.line_height();
    }
  }
  if (n.kind == Node::Kind::Scroll) p.canvas.push_clip(r);
  for (const Node& c : n.children) paint(c, p, x, y);
  if (n.kind == Node::Kind::Scroll) p.canvas.pop_clip();
  if (n.kind == Node::Kind::Scroll && n.bar_ && n.scroll_->limit() >= 1) {
    const Scroll& s = *n.scroll_;
    const float w = std::max(2.f, std::round(p.font.advance() * 0.25f));
    const float h = std::min(r.h, std::max(w * 6, static_cast<float>(r.h * s.view / s.content)));
    p.canvas.rect({r.right() - w, r.y + static_cast<float>((r.h - h) * (s.y / s.limit())), w, h}, *n.bar_, w / 2);
  }
}

std::vector<Node*> path(Node& n, float x, float y) {
  std::vector<Node*> out;
  const bool inside = n.rect.contains(x, y);
  if (!inside && n.kind != Node::Kind::Layers) return out;
  for (auto c = n.children.rbegin(); c != n.children.rend(); ++c) {
    std::vector<Node*> deeper = path(*c, x, y);
    // In layers, look through parts of a layer that can't be used.
    const bool usable = n.kind != Node::Kind::Layers || std::any_of(deeper.begin(), deeper.end(), [](Node* d) {
      return d->on_click_ || d->on_mouse_ || d->on_key_ || d->hover_ || d->scroll_ || !d->id_.empty();
    });
    if ((!deeper.empty() && usable) || (n.kind == Node::Kind::Layers && c->block_)) {
      out = std::move(deeper);
      break;
    }
  }
  if (inside) out.insert(out.begin(), &n);
  return out;
}

const std::string* hit(const Node& n, float x, float y) {
  if (!n.rect.contains(x, y)) return nullptr;
  for (auto c = n.children.rbegin(); c != n.children.rend(); ++c)
    if (const std::string* id = hit(*c, x, y)) return id;
  return n.id_.empty() ? nullptr : &n.id_;
}

void paint_selection(const Node& n, Paint p, float x, float y, const Selection& s, Color c) {
  if (s.empty()) return;
  each_line(n, p.font, x, y, [&](const Line& l, Font& f, float lx, float ly) {
    const float adv = f.advance(), lh = f.line_height();
    // `s` is relative to the same origin as `n`, so compare without (x, y).
    auto [a, b] = selected_cols(l, lx - x, ly - y, adv, lh, s);
    if (b > a) p.canvas.rect({lx + a * adv, ly, (b - a) * adv, lh}, c);
  });
}

void selected(const Node& n, Font& font, float x, float y, const Selection& s, std::vector<Piece>& out) {
  if (s.empty()) return;
  each_line(n, font, x, y, [&](const Line& l, Font& f, float lx, float ly) {
    auto [a, b] = selected_cols(l, lx, ly, f.advance(), f.line_height(), s);
    const std::string all = l.text();
    std::string part;
    int at = 0;
    for (size_t i = 0; i < all.size();) {
      Cluster c = next_cluster(all, i);
      if (at >= a && at < b) part += c.bytes;
      at += c.cols;
    }
    // Keep blank lines that are inside the selection.
    const float top = std::min(s.y0, s.y1), bottom = std::max(s.y0, s.y1);
    if (!part.empty() || (l.cols == 0 && ly >= top && ly + f.line_height() <= bottom))
      out.push_back({lx, ly, part, l.wrapped && b == l.cols, l.space});
  });
}

std::string join(std::vector<Piece> v) {
  std::stable_sort(v.begin(), v.end(), [](const Piece& a, const Piece& b) { return a.y != b.y ? a.y < b.y : a.x < b.x; });
  std::string out;
  for (size_t i = 0; i < v.size(); ++i) {
    if (i) out += v[i].y == v[i - 1].y ? (out.ends_with(' ') ? "" : " ") : v[i - 1].wrapped ? (v[i - 1].space ? " " : "") : "\n";
    out += v[i].text;
  }
  return out;
}

}  // namespace axtui
