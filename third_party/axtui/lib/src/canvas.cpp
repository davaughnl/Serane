#include "axtui/canvas.hpp"

#include <cmath>
#include <cstring>

namespace axtui {

namespace {
// The first and last pixel of a range, kept within the clip. Any number is safe, because
// it's limited before it becomes an int. NaN gives an empty range.
int first_pixel(float v, int lo, int hi) {
  if (!(v < static_cast<float>(hi))) return std::max(lo, hi);
  return v <= static_cast<float>(lo) ? lo : static_cast<int>(std::floor(v));
}
int last_pixel(float v, int lo, int hi) {
  if (!(v > static_cast<float>(lo))) return lo;
  return v >= static_cast<float>(hi) ? hi : static_cast<int>(std::ceil(v));
}
}  // namespace

Color mix(Color a, Color b, float t) {
  t = std::clamp(t, 0.f, 1.f);
  auto m = [&](uint8_t x, uint8_t y) { return static_cast<uint8_t>(std::lround(x + (y - x) * t)); };
  return {m(a.r, b.r), m(a.g, b.g), m(a.b, b.b), a.a + (b.a - a.a) * t};
}

void Canvas::resize(int w, int h) {
  w_ = std::max(1, w);
  h_ = std::max(1, h);
  px_.assign(static_cast<size_t>(w_) * h_ * 4, 255);
  clip_ = {0, 0, w_, h_};
  clips_.clear();
}

void Canvas::clear(Color c) {
  const uint8_t one[4] = {c.r, c.g, c.b, 255};
  for (size_t i = 0; i < static_cast<size_t>(w_) * 4; i += 4) std::memcpy(px_.data() + i, one, 4);
  for (int y = 1; y < h_; ++y) std::memcpy(px_.data() + static_cast<size_t>(y) * w_ * 4, px_.data(), static_cast<size_t>(w_) * 4);
}

void Canvas::push_clip(Rect r) {
  clips_.push_back(clip_);
  const Clip c = clip_;
  clip_ = {first_pixel(r.x, c.x0, c.x1), first_pixel(r.y, c.y0, c.y1), last_pixel(r.right(), c.x0, c.x1), last_pixel(r.bottom(), c.y0, c.y1)};
  clip_.x1 = std::max(clip_.x0, clip_.x1);  // empty, if they don't overlap
  clip_.y1 = std::max(clip_.y0, clip_.y1);
}

void Canvas::pop_clip() {
  clip_ = clips_.back();
  clips_.pop_back();
}

bool Canvas::clipped_out(Rect r) const {
  return r.right() <= clip_.x0 || r.x >= clip_.x1 || r.bottom() <= clip_.y0 || r.y >= clip_.y1;
}

// Distance from the edge of a rounded rectangle gives smooth corners and borders.
void Canvas::rounded(Rect r, Color c, float radius, float thickness) {
  if (r.w <= 0 || r.h <= 0 || c.a <= 0) return;
  radius = std::min({radius, r.w / 2, r.h / 2});
  const float cx = r.x + r.w / 2, cy = r.y + r.h / 2;
  const int x0 = first_pixel(r.x, clip_.x0, clip_.x1);
  const int x1 = last_pixel(r.right(), clip_.x0, clip_.x1);
  const int y0 = first_pixel(r.y, clip_.y0, clip_.y1);
  const int y1 = last_pixel(r.bottom(), clip_.y0, clip_.y1);
  if (x0 >= x1 || y0 >= y1) return;
  const float edge = std::max(radius, thickness) + 1;
  for (int y = y0; y < y1; ++y) {
    uint8_t* p = px_.data() + (static_cast<size_t>(y) * w_ + x0) * 4;
    const bool inner_row = y > r.y + edge && y < r.bottom() - edge;
    if (thickness <= 0 && y >= r.y + radius + 1 && y + 1 <= r.bottom() - radius - 1) {
      // Between the corners, only the first and last pixels can be partly covered.
      const int a = std::clamp(first_pixel(r.x + 1.5f, x0, x1), x0, x1), b = std::clamp(last_pixel(r.right() - 2.5f, a, x1), a, x1);
      auto side = [&](int lo, int hi) {
        for (int x = lo; x < hi; ++x) {
          const float cover = std::clamp(0.5f - (std::fabs(x + 0.5f - cx) - r.w / 2), 0.f, 1.f);
          if (cover > 0) blend(px_.data() + (static_cast<size_t>(y) * w_ + x) * 4, c, cover * c.a);
        }
      };
      side(x0, a);
      side(b, x1);
      span(a, b, y, c);
      continue;
    }
    for (int x = x0; x < x1; ++x, p += 4) {
      float cover = 1;
      if (inner_row && x > r.x + edge && x < r.right() - edge) {
        if (thickness > 0) {
          int skip = std::min(x1, static_cast<int>(r.right() - edge)) - x - 1;
          if (skip > 0) x += skip, p += static_cast<size_t>(skip) * 4;
          continue;
        }
      } else {
        float qx = std::fabs(x + 0.5f - cx) - (r.w / 2 - radius);
        float qy = std::fabs(y + 0.5f - cy) - (r.h / 2 - radius);
        float d = std::hypot(std::max(qx, 0.f), std::max(qy, 0.f)) + std::min(std::max(qx, qy), 0.f) - radius;
        cover = std::clamp(0.5f - d, 0.f, 1.f);
        if (thickness > 0) cover -= std::clamp(0.5f - d - thickness, 0.f, 1.f);
      }
      if (cover > 0) blend(p, c, cover * c.a);
    }
  }
}

// A run of whole pixels. The same as blending each one, but the compiler can do many at once.
void Canvas::span(int x0, int x1, int y, Color c) {
  if (x1 <= x0) return;
  uint8_t* p = px_.data() + (static_cast<size_t>(y) * w_ + x0) * 4;
  const int k = static_cast<int>(c.a * 256 + 0.5f), n = x1 - x0;
  if (k >= 256) {
    const uint8_t one[4] = {c.r, c.g, c.b, 255};
    for (int i = 0; i < n; ++i) std::memcpy(p + i * 4, one, 4);
    return;
  }
  const int r = c.r, g = c.g, b = c.b;
  for (int i = 0; i < n; ++i) {
    p[i * 4] = static_cast<uint8_t>(p[i * 4] + ((r - p[i * 4]) * k) / 256);
    p[i * 4 + 1] = static_cast<uint8_t>(p[i * 4 + 1] + ((g - p[i * 4 + 1]) * k) / 256);
    p[i * 4 + 2] = static_cast<uint8_t>(p[i * 4 + 2] + ((b - p[i * 4 + 2]) * k) / 256);
  }
}

void Canvas::pixel(int x, int y, Color c) {
  if (c.a <= 0 || x < clip_.x0 || x >= clip_.x1 || y < clip_.y0 || y >= clip_.y1) return;
  blend(px_.data() + (static_cast<size_t>(y) * w_ + x) * 4, c, c.a);
}

void Canvas::rect(Rect r, Color c, float radius) { rounded(r, c, radius, 0); }
void Canvas::border(Rect r, Color c, float radius, float thickness) { rounded(r, c, radius, thickness); }

void Canvas::dot(float cx, float cy, float radius, Color c, float glow) {
  if (c.a <= 0 || !(radius > 0) || !std::isfinite(cx + cy + radius + glow)) return;
  const float reach = glow > 0 ? radius * 3.4f : radius + 1;
  const int x0 = first_pixel(cx - reach, clip_.x0, clip_.x1), x1 = last_pixel(cx + reach, clip_.x0, clip_.x1);
  const int y0 = first_pixel(cy - reach, clip_.y0, clip_.y1), y1 = last_pixel(cy + reach, clip_.y0, clip_.y1);
  if (x0 >= x1 || y0 >= y1) return;
  auto cover = [&](float dx, float dy) {
    const float d = std::sqrt(dx * dx + dy * dy);
    float a = std::clamp(radius + 0.5f - d, 0.f, 1.f);
    if (glow > 0 && d < reach) {
      const float fall = 1 - d / reach;
      a += (1 - a) * glow * fall * fall * fall;
    }
    return std::min(1.f, a);
  };
  // Grids draw the same dot over and over, so keep the shape of the last one. That's only
  // exact when the centre is at a simple fraction of a pixel, as it is in a grid.
  const float fx = cx - std::floor(cx), fy = cy - std::floor(cy);
  const int side = static_cast<int>(std::ceil(std::min(reach, 1000.f))) + 1, size = side * 2;
  const bool exact = fx * 4 == std::floor(fx * 4) && fy * 4 == std::floor(fy * 4) && std::fabs(cx) < 1e5f && std::fabs(cy) < 1e5f;
  if (!exact || reach > 128) {
    for (int y = y0; y < y1; ++y) {
      uint8_t* p = px_.data() + (static_cast<size_t>(y) * w_ + x0) * 4;
      for (int x = x0; x < x1; ++x, p += 4)
        if (const float a = cover(x + 0.5f - cx, y + 0.5f - cy); a > 0.004f) blend(p, c, a * c.a);
    }
    return;
  }
  DotShape& m = dot_;
  if (m.radius != radius || m.glow != glow || m.fx != fx || m.fy != fy) {
    m = {radius, glow, fx, fy, std::vector<float>(static_cast<size_t>(size) * size), std::vector<std::pair<int, int>>(size)};
    for (int y = 0; y < size; ++y) {
      int first = size, last = 0;  // of the pixels that show
      for (int x = 0; x < size; ++x) {
        const float a = cover(x - side + 0.5f - fx, y - side + 0.5f - fy);
        m.cover[static_cast<size_t>(y) * size + x] = a > 0.004f ? a : 0;
        if (a > 0.004f) first = std::min(first, x), last = x + 1;
      }
      m.rows[y] = {first, last};
    }
  }
  const int left = static_cast<int>(std::floor(cx)) - side, top = static_cast<int>(std::floor(cy)) - side;
  for (int y = y0; y < y1; ++y) {
    const auto [first, last] = m.rows[y - top];
    const float* a = m.cover.data() + static_cast<size_t>(y - top) * size - left;
    uint8_t* row = px_.data() + static_cast<size_t>(y) * w_ * 4;
    for (int x = std::max(x0, left + first); x < std::min(x1, left + last); ++x) blend(row + static_cast<size_t>(x) * 4, c, a[x] * c.a);
  }
}

void Canvas::line(float ax, float ay, float bx, float by, float thickness, Color c) {
  if (!std::isfinite(ax + ay + bx + by) || thickness <= 0) return;
  const float dx = bx - ax, dy = by - ay, len = dx * dx + dy * dy, reach = thickness / 2 + 1;
  const int y0 = first_pixel(std::min(ay, by) - reach, clip_.y0, clip_.y1);
  const int y1 = last_pixel(std::max(ay, by) + reach, clip_.y0, clip_.y1);
  for (int y = y0; y < y1; ++y) {
    // Only look at the part of the line that can reach this row.
    float t0 = 0, t1 = 1;
    if (std::fabs(dy) > 1e-3f) {
      t0 = std::clamp((y - reach - ay) / dy, 0.f, 1.f);
      t1 = std::clamp((y + 1 + reach - ay) / dy, 0.f, 1.f);
    }
    const float lo = ax + dx * t0, hi = ax + dx * t1;
    const int x0 = first_pixel(std::min(lo, hi) - reach, clip_.x0, clip_.x1);
    const int x1 = last_pixel(std::max(lo, hi) + reach, clip_.x0, clip_.x1);
    for (int x = x0; x < x1; ++x) {
      const float px = x + 0.5f - ax, py = y + 0.5f - ay;
      const float t = len > 0 ? std::clamp((px * dx + py * dy) / len, 0.f, 1.f) : 0;
      const float a = std::clamp(thickness / 2 + 0.5f - std::hypot(px - dx * t, py - dy * t), 0.f, 1.f);
      if (a > 0) blend(px_.data() + (static_cast<size_t>(y) * w_ + x) * 4, c, a * c.a);
    }
  }
}

void Canvas::gradient(Rect r, Color top, Color bottom, float radius) {
  const int y0 = first_pixel(r.y, clip_.y0, clip_.y1);
  const int y1 = last_pixel(r.bottom(), clip_.y0, clip_.y1);
  for (int y = y0; y < y1; ++y) {
    push_clip({static_cast<float>(clip_.x0), static_cast<float>(y), static_cast<float>(clip_.x1 - clip_.x0), 1});
    rect(r, mix(top, bottom, (y + 0.5f - r.y) / r.h), radius);
    pop_clip();
  }
}

void Canvas::area(const std::vector<std::pair<float, float>>& pts, float base, Color top, Color bottom) {
  if (pts.size() < 2 || !std::isfinite(base)) return;
  float highest = base;
  for (auto& p : pts) {
    if (!std::isfinite(p.first + p.second)) return;
    highest = std::min(highest, p.second);
  }
  const float tall = std::max(1.f, base - highest);
  const int x0 = first_pixel(pts.front().first, clip_.x0, clip_.x1);
  const int x1 = last_pixel(pts.back().first, clip_.x0, clip_.x1);
  const int first = first_pixel(highest, clip_.y0, clip_.y1), bottom_row = last_pixel(base, clip_.y0, clip_.y1);
  std::vector<Color> colors;
  for (int y = first; y < bottom_row; ++y) colors.push_back(mix(top, bottom, (y + 0.5f - highest) / tall));
  size_t i = 0;
  for (int x = x0; x < x1; ++x) {
    const float cx = std::clamp(x + 0.5f, pts.front().first, pts.back().first);
    while (i + 2 < pts.size() && pts[i + 1].first < cx) ++i;
    const auto& [ax, ay] = pts[i];
    const auto& [bx, by] = pts[i + 1];
    const float edge = bx > ax ? ay + (by - ay) * std::clamp((cx - ax) / (bx - ax), 0.f, 1.f) : by;
    const int y0 = first_pixel(edge, clip_.y0, clip_.y1);
    const int y1 = last_pixel(base, clip_.y0, clip_.y1);
    for (int y = y0; y < y1; ++y) {
      const Color c = colors[static_cast<size_t>(y - first)];
      const float a = std::clamp(y + 1 - edge, 0.f, 1.f) * std::clamp(base - y, 0.f, 1.f);
      blend(px_.data() + (static_cast<size_t>(y) * w_ + x) * 4, c, a * c.a);
    }
  }
}

void Canvas::ring(float cx, float cy, float radius, float thickness, float from, float to, Color c) {
  if (to <= from || radius <= 0 || thickness <= 0 || !std::isfinite(cx + cy + radius + thickness + from + to)) return;
  constexpr float kTurn = 6.2831853f;
  const float span = std::min(1.f, to - from), start = from - std::floor(from), reach = radius + thickness / 2 + 1;
  const bool whole = span >= 1;
  auto end = [&](float turn, float& x, float& y) { x = std::sin(turn * kTurn) * radius, y = -std::cos(turn * kTurn) * radius; };
  float ax, ay, bx, by;
  end(start, ax, ay);
  end(start + span, bx, by);
  const int x0 = first_pixel(cx - reach, clip_.x0, clip_.x1);
  const int x1 = last_pixel(cx + reach, clip_.x0, clip_.x1);
  const int y0 = first_pixel(cy - reach, clip_.y0, clip_.y1);
  const int y1 = last_pixel(cy + reach, clip_.y0, clip_.y1);
  for (int y = y0; y < y1; ++y)
    for (int x = x0; x < x1; ++x) {
      const float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
      float d = std::fabs(std::hypot(dx, dy) - radius);
      if (d > thickness / 2 + 1) continue;
      if (!whole) {
        float turn = std::atan2(dx, -dy) / kTurn - start;
        turn -= std::floor(turn);
        if (turn > span) d = std::min(std::hypot(dx - ax, dy - ay), std::hypot(dx - bx, dy - by));
      }
      const float a = std::clamp(thickness / 2 + 0.5f - d, 0.f, 1.f);
      if (a > 0) blend(px_.data() + (static_cast<size_t>(y) * w_ + x) * 4, c, a * c.a);
    }
}

void Canvas::image(const Bitmap& b, Rect r, float radius, float alpha) {
  if (b.empty() || r.w <= 0 || r.h <= 0 || !std::isfinite(r.x + r.y + r.w + r.h)) return;
  radius = std::min({std::max(0.f, radius), r.w / 2, r.h / 2});
  const int x0 = first_pixel(r.x, clip_.x0, clip_.x1);
  const int x1 = last_pixel(r.right(), clip_.x0, clip_.x1);
  const int y0 = first_pixel(r.y, clip_.y0, clip_.y1);
  const int y1 = last_pixel(r.bottom(), clip_.y0, clip_.y1);
  // At its own size on whole pixels, each pixel is simply copied.
  const bool same = r.w == static_cast<float>(b.w) && r.h == static_cast<float>(b.h) && r.x == std::floor(r.x) && r.y == std::floor(r.y) &&
                    std::fabs(r.x) < 1e6f && std::fabs(r.y) < 1e6f;
  if (same && radius <= 0) {
    for (int y = y0; y < y1; ++y) {
      const uint8_t* src = b.rgba.data() + (static_cast<size_t>(y - static_cast<int>(r.y)) * b.w + (x0 - static_cast<int>(r.x))) * 4;
      uint8_t* p = px_.data() + (static_cast<size_t>(y) * w_ + x0) * 4;
      for (int x = x0; x < x1; ++x, src += 4, p += 4) blend(p, {src[0], src[1], src[2], 1}, src[3] / 255.f * alpha);
    }
    return;
  }
  for (int y = y0; y < y1; ++y) {
    const float v = std::clamp((y + 0.5f - r.y) / r.h * b.h - 0.5f, 0.f, b.h - 1.f);
    const int v0 = static_cast<int>(v), v1 = std::min(v0 + 1, b.h - 1);
    for (int x = x0; x < x1; ++x) {
      const float qx = std::fabs(x + 0.5f - r.x - r.w / 2) - (r.w / 2 - radius);
      const float qy = std::fabs(y + 0.5f - r.y - r.h / 2) - (r.h / 2 - radius);
      const float edge = std::hypot(std::max(qx, 0.f), std::max(qy, 0.f)) + std::min(std::max(qx, qy), 0.f) - radius;
      const float cover = std::clamp(0.5f - edge, 0.f, 1.f) * alpha;
      if (cover <= 0) continue;
      const float u = std::clamp((x + 0.5f - r.x) / r.w * b.w - 0.5f, 0.f, b.w - 1.f);
      const int u0 = static_cast<int>(u), u1 = std::min(u0 + 1, b.w - 1);
      const float fu = u - u0, fv = v - v0;
      float sum[4] = {0, 0, 0, 0};
      const int us[] = {u0, u1}, vs[] = {v0, v1};
      for (int j = 0; j < 2; ++j)
        for (int i = 0; i < 2; ++i) {
          const uint8_t* s = b.rgba.data() + (static_cast<size_t>(vs[j]) * b.w + us[i]) * 4;
          const float k = (i ? fu : 1 - fu) * (j ? fv : 1 - fv) * s[3];
          for (int n = 0; n < 3; ++n) sum[n] += s[n] * k;
          sum[3] += k;
        }
      if (sum[3] <= 0) continue;
      auto byte = [&](float f) { return static_cast<uint8_t>(std::min(255.f, f / sum[3] + 0.5f)); };
      blend(px_.data() + (static_cast<size_t>(y) * w_ + x) * 4, {byte(sum[0]), byte(sum[1]), byte(sum[2]), 1},
            std::min(1.f, sum[3] / 255) * cover);
    }
  }
}

Bitmap resized(const Bitmap& b, int w, int h) {
  Bitmap out;
  if (b.empty() || w <= 0 || h <= 0) return out;
  // One direction at a time. Each new pixel is the average of the ones it covers, with
  // colours weighted by how opaque they are.
  auto shrink = [](const std::vector<float>& in, int from, int lines, int to, bool across) {
    std::vector<float> o(static_cast<size_t>(to) * lines * 4, 0);
    const double scale = static_cast<double>(from) / to;
    for (int i = 0; i < to; ++i) {
      double lo = i * scale, hi = (i + 1) * scale;
      if (scale < 1) lo = std::clamp((i + 0.5) * scale - 0.5, 0.0, from - 1.0), hi = lo + 1;
      for (int k = static_cast<int>(lo); k < std::min<double>(from, hi); ++k) {
        const float weight = static_cast<float>((std::min<double>(hi, k + 1) - std::max<double>(lo, k)) / (hi - lo));
        for (int line = 0; line < lines; ++line) {
          const size_t src = across ? static_cast<size_t>(line) * from + k : static_cast<size_t>(k) * lines + line;
          const size_t dst = across ? static_cast<size_t>(line) * to + i : static_cast<size_t>(i) * lines + line;
          for (int n = 0; n < 4; ++n) o[dst * 4 + n] += in[src * 4 + n] * weight;
        }
      }
    }
    return o;
  };
  std::vector<float> f(static_cast<size_t>(b.w) * b.h * 4);
  for (size_t i = 0; i < f.size(); i += 4) {
    const float a = b.rgba[i + 3] / 255.f;
    for (int n = 0; n < 3; ++n) f[i + n] = b.rgba[i + n] * a;
    f[i + 3] = a;
  }
  f = shrink(f, b.w, b.h, w, true);
  f = shrink(f, b.h, w, h, false);
  out.w = w;
  out.h = h;
  out.rgba.resize(f.size());
  for (size_t i = 0; i < f.size(); i += 4) {
    const float a = f[i + 3];
    for (int n = 0; n < 3; ++n) out.rgba[i + n] = a > 0 ? static_cast<uint8_t>(std::clamp(f[i + n] / a + 0.5f, 0.f, 255.f)) : 0;
    out.rgba[i + 3] = static_cast<uint8_t>(std::clamp(a * 255 + 0.5f, 0.f, 255.f));
  }
  return out;
}

void Canvas::glyph(const Glyph& g, int x, int baseline, Color c) {
  const int gx = x + g.left, gy = baseline - g.top;
  const int x0 = std::max(clip_.x0, gx), x1 = std::min(clip_.x1, gx + g.w);
  const int y0 = std::max(clip_.y0, gy), y1 = std::min(clip_.y1, gy + g.h);
  for (int yy = y0; yy < y1; ++yy) {
    uint8_t* p = px_.data() + (static_cast<size_t>(yy) * w_ + x0) * 4;
    for (int xx = x0; xx < x1; ++xx, p += 4) {
      size_t at = static_cast<size_t>(yy - gy) * g.w + (xx - gx);
      if (g.color) {
        const uint8_t* s = g.data.data() + at * 4;  // premultiplied
        for (int k = 0; k < 3; ++k) p[k] = static_cast<uint8_t>(std::min(255.f, s[k] * c.a + p[k] * (1 - s[3] / 255.f * c.a)));
      } else if (g.data[at]) {
        blend(p, c, g.data[at] / 255.f * c.a);
      }
    }
  }
}

}  // namespace axtui
