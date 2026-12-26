// Layout: rows and columns of text and custom drawing, like a small flexbox.
//
//   Node n = col({row({text("Name", fg, true), spacer(), text(value, faint)}), text(note, fg)}).gap(8).pad(16, 12);
//   float height = layout(n, font, width);
//   paint(n, {canvas, font}, x, y);
#pragma once
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "axtui/canvas.hpp"
#include "axtui/font.hpp"

namespace axtui {

struct Event;

struct Span {
  std::string text;
  Color color;
  bool bold = false;
};

struct Line {
  std::vector<Span> spans;
  int cols = 0;
  bool wrapped = false;  // continues on the next line, so copying adds no newline
  bool space = false;    // wrapped at a space, which isn't drawn but is copied
  std::string text() const;
};

// Wraps at spaces, or inside words too long for a line. Newlines always break.
std::vector<Line> wrap(const std::vector<Span>& spans, int cols);
// One line, cut with an ellipsis if needed.
Line elide(const std::vector<Span>& spans, int cols);

struct Paint {
  Canvas& canvas;
  Font& font;
};

enum class Align { Start, Center, End };

// Where a scrolling area is. Keep it between frames. Positions are doubles, because a
// list of a million rows is taller than a float can measure to the pixel.
struct Scroll {
  double y = 0, target = 0, content = 0, view = 0;
  bool sticky = false;  // stays at the end while content is added, unless scrolled away
  bool follow = true;   // used when sticky: it's at the end

  double limit() const { return content > view ? content - view : 0; }
  void by(double dy);
  void to(double y);
  void show(double top, double bottom);       // scrolls only as far as it has to
  void fit(double view, double content);      // after either changes
  bool step(double dt, bool motion = true);   // moves towards the target; true if it isn't there yet
};

struct Mouse {
  enum class Type { Press, Drag, Release };
  Type type;
  float x, y, w, h;  // relative to the node, and the node's size
  bool inside() const { return x >= 0 && y >= 0 && x < w && y < h; }
};

struct Node {
  enum class Kind { Row, Col, Text, Custom, Scroll, Layers };
  Kind kind = Kind::Col;
  std::vector<Node> children;
  std::vector<Span> spans;
  std::function<void(Paint&, Rect)> draw;
  std::string id_;  // reported by hit()
  float gap_ = 0, grow_ = 0, width_ = -1, height_ = -1, radius_ = 0;
  float pad_x = 0, pad_y = 0, pad_left = 0, scale_ = 1;
  bool one_line = false, center_ = false, hug_ = false, block_ = false, hovered = false;
  Align align_ = Align::Start;
  std::optional<Color> fill_, border_, hover_, bar_;
  Scroll* scroll_ = nullptr;
  double content_ = -1, content_y = 0;  // for a Scroll that only has the rows that show

  // Used by Ui. These must not refer to anything that is gone when the frame has been drawn.
  std::function<void()> on_click_;
  std::function<void(const Mouse&)> on_mouse_;       // needs an id, to keep getting drags
  std::function<bool(const Event&)> on_key_;         // when focused; returns whether it used the key

  // Set by layout(), relative to the root.
  Rect rect;
  std::vector<Line> lines;

  // These return a new node rather than a reference to this one, so `n = std::move(n).gap(8)`
  // is safe.
  Node gap(float v) && { gap_ = v; return std::move(*this); }
  Node pad(float x, float y) && { pad_x = x, pad_y = y; return std::move(*this); }
  Node indent(float v) && { pad_left = v; return std::move(*this); }
  Node grow(float v = 1) && { grow_ = v; return std::move(*this); }
  Node width(float v) && { width_ = v; return std::move(*this); }
  Node height(float v) && { height_ = v; return std::move(*this); }
  Node fill(Color c, float radius = 0) && { fill_ = c, radius_ = radius; return std::move(*this); }
  Node border(Color c, float radius) && { border_ = c, radius_ = radius; return std::move(*this); }
  Node center() && { center_ = true; return std::move(*this); }  // children of a row, vertically
  Node clip() && { one_line = true; return std::move(*this); }   // text: one line
  Node align(Align v) && { align_ = v; return std::move(*this); }  // what's inside, across
  Node hug() && { hug_ = true; return std::move(*this); }          // a background only as wide as what's inside
  Node scale(float v) && { scale_ = v; return std::move(*this); }  // text: times the normal size
  Node hover(Color c, float radius = -1) && { hover_ = c; if (radius >= 0) radius_ = radius; return std::move(*this); }
  Node block() && { block_ = true; return std::move(*this); }      // in layers: nothing below it can be used
  Node on_click(std::function<void()> f) && { on_click_ = std::move(f); return std::move(*this); }
  Node on_mouse(std::string id, std::function<void(const Mouse&)> f) && { id_ = std::move(id), on_mouse_ = std::move(f); return std::move(*this); }
  Node on_key(std::string id, std::function<bool(const Event&)> f) && { id_ = std::move(id), on_key_ = std::move(f); return std::move(*this); }
  Node bar(Color c) && { bar_ = c; return std::move(*this); }      // scroll: shows where it is
  Node id(std::string v) && { id_ = std::move(v); return std::move(*this); }
};

Node row(std::vector<Node> children);
Node col(std::vector<Node> children);
Node text(std::string s, Color c, bool bold = false);
Node rich(std::vector<Span> spans);
Node spacer();               // takes the room left in a row, or in a column with a set height
Node space(float height);
Node custom(float width, float height, std::function<void(Paint&, Rect)> draw);  // below 0 fills
Node scroll(Scroll& s, Node child);        // as tall as its height() or grow() makes it
Node layers(std::vector<Node> children);   // on top of each other, the last one on top

// Lays `n` out in `width` pixels and returns its height. In a row, children that don't
// grow get the width they need, and the others share the rest.
//
// A column whose height is set does the same down the page. Its height is set by height(),
// by `height` below, or by growing in (or being in a row of) something whose height is set.
float layout(Node& n, Font& font, float width, float height = -1);
void paint(const Node& n, Paint p, float x, float y);
// The id of the innermost node with one at this point, relative to the root.
const std::string* hit(const Node& n, float x, float y);
// The nodes at this point, from the root to the innermost one.
std::vector<Node*> path(Node& n, float x, float y);

// Text selection by position. It stays correct while text is added below.
struct Selection {
  float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
  bool active = false;
  bool empty() const { return !active || (x0 == x1 && y0 == y1); }
};
void paint_selection(const Node& n, Paint p, float x, float y, const Selection& s, Color c);
struct Piece {
  float x, y;
  std::string text;
  bool wrapped, space;
};
// Adds the selected part of every line in `n`, which was painted at (0, y).
void selected(const Node& n, Font& font, float x, float y, const Selection& s, std::vector<Piece>& out);
std::string join(std::vector<Piece> pieces);

}  // namespace axtui
