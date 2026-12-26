// A pixel buffer with the few shapes the interface needs.
#pragma once
#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace axtui {

struct Rect {
  float x = 0, y = 0, w = 0, h = 0;
  bool contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
  float right() const { return x + w; }
  float bottom() const { return y + h; }
};

struct Color {
  uint8_t r = 0, g = 0, b = 0;
  float a = 1;
  Color alpha(float k) const { return {r, g, b, a * k}; }
};
constexpr Color rgb(uint32_t hex) {
  return {static_cast<uint8_t>(hex >> 16), static_cast<uint8_t>(hex >> 8), static_cast<uint8_t>(hex), 1};
}
Color mix(Color a, Color b, float t);

struct Glyph {
  int w = 0, h = 0, left = 0, top = 0;  // top is above the baseline
  bool color = false;                   // RGBA, such as an emoji, instead of coverage
  std::vector<uint8_t> data;
};

// A picture: rows of R, G, B, A bytes, not premultiplied.
struct Bitmap {
  int w = 0, h = 0;
  std::vector<uint8_t> rgba;
  bool empty() const { return w <= 0 || h <= 0 || rgba.size() < static_cast<size_t>(w) * h * 4; }
};
// A smooth copy of another size. Draw this instead of shrinking a big picture every frame.
Bitmap resized(const Bitmap& b, int w, int h);

class Canvas {
 public:
  Canvas() = default;
  Canvas(int w, int h) { resize(w, h); }
  void resize(int w, int h);
  int width() const { return w_; }
  int height() const { return h_; }
  // Rows of R, G, B, A bytes. Always opaque.
  const uint8_t* data() const { return px_.data(); }
  const uint8_t* row(int y) const { return px_.data() + static_cast<size_t>(y) * w_ * 4; }

  void clear(Color c);
  void pixel(int x, int y, Color c);
  void rect(Rect r, Color c, float radius = 0);
  void border(Rect r, Color c, float radius, float thickness);
  // A soft-edged dot. `glow` above 0 adds light around it.
  void dot(float cx, float cy, float radius, Color c, float glow = 0);
  void line(float x0, float y0, float x1, float y1, float thickness, Color c);  // with round ends
  // From `top` to `bottom`, whose transparency can differ too.
  void gradient(Rect r, Color top, Color bottom, float radius = 0);
  // Fills between a line, whose points go left to right, and `base` below it.
  void area(const std::vector<std::pair<float, float>>& points, float base, Color top, Color bottom);
  // Part of a circle, clockwise. Angles are in turns, and 0 is the top.
  void ring(float cx, float cy, float radius, float thickness, float from, float to, Color c);
  void image(const Bitmap& b, Rect r, float radius = 0, float alpha = 1);
  void glyph(const Glyph& g, int x, int baseline, Color c);

  // Limits drawing to `r` within the current limit, until pop_clip().
  void push_clip(Rect r);
  void pop_clip();
  bool clipped_out(Rect r) const;

 private:
  struct Clip { int x0, y0, x1, y1; };
  void blend(uint8_t* p, Color c, float a) {
    int k = static_cast<int>(a * 256 + 0.5f);
    p[0] = static_cast<uint8_t>(p[0] + ((c.r - p[0]) * k) / 256);
    p[1] = static_cast<uint8_t>(p[1] + ((c.g - p[1]) * k) / 256);
    p[2] = static_cast<uint8_t>(p[2] + ((c.b - p[2]) * k) / 256);
  }
  void rounded(Rect r, Color c, float radius, float thickness);
  void span(int x0, int x1, int y, Color c);

  struct DotShape {
    float radius = -1, glow = 0, fx = 0, fy = 0;
    std::vector<float> cover;
    std::vector<std::pair<int, int>> rows;  // which pixels show in each
  };
  DotShape dot_;

  int w_ = 0, h_ = 0;
  std::vector<uint8_t> px_;
  Clip clip_{0, 0, 0, 0};
  std::vector<Clip> clips_;
};

}  // namespace axtui
