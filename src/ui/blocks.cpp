#include "ui/blocks.hpp"

#include <algorithm>
#include <cmath>

#include "axtui/widgets.hpp"
#include "ui/logo.hpp"

using namespace axtui;

namespace ax::ui::blocks {

namespace {
constexpr float kRise = 0.7f;   // seconds a letter of the wordmark takes to rise into place
constexpr float kDone = 1.6f;   // the wordmark and horizon have settled by now
constexpr float kPi = 3.14159265f;

float ease_out(float t) { return 1 - (1 - t) * (1 - t) * (1 - t); }
float smooth(float t) {
  t = std::clamp(t, 0.f, 1.f);
  return t * t * (3 - 2 * t);
}

// The aurora gradient, teal to cyan to violet to coral, at u in [0, 1].
Color aurora(const Palette& p, float u) {
  u = std::clamp(u, 0.f, 1.f) * 3;
  if (u < 1) return mix(p.teal, p.cyan, u);
  if (u < 2) return mix(p.cyan, p.violet, u - 1);
  return mix(p.violet, p.coral, u - 2);
}

// One small square dot with its corner on a whole pixel.
void dot(Canvas& c, float x, float y, float size, Color color) {
  c.rect({std::round(x - size / 2), std::round(y - size / 2), size, size}, color);
}
}  // namespace

Palette palette(const Theme& t) {
  if (t.dark)
    return {rgb(0x101426), rgb(0x14d8b8), rgb(0xff7a66), rgb(0x8b6cff), rgb(0x2fb9ff), rgb(0xf2f5ff), rgb(0x2fd48a)};
  return {rgb(0x14182e), rgb(0x0a9b84), rgb(0xe85a44), rgb(0x6a4de0), rgb(0x1288d8), rgb(0xe8ecff), rgb(0x168a4c)};
}

void tint(Theme& t) {
  const Palette p = palette(t);
  t.blue = t.dark ? mix(p.violet, rgb(0xffffff), 0.28f) : p.violet;
  t.red = p.coral;
  t.amber = t.dark ? p.teal : rgb(0x0a7a68);
  t.green = t.dark ? rgb(0x4fd48a) : p.green;
}

Color brand(const Theme& t) { return palette(t).teal; }

void block(Canvas& c, float x, float y, float size, Color color) {
  const float gap = size >= 5 ? 1 : 0;
  c.rect({std::round(x), std::round(y), size - gap, size - gap}, color);
}

bool splash(Canvas& c, Rect r, const Theme& t, float age, float mouse_x, float mouse_y) {
  (void)mouse_x;
  (void)mouse_y;
  const Palette p = palette(t);
  // The wordmark, centered a little above the middle, in clean pixel blocks with air around it.
  const float cell = std::floor(std::min(r.w * 0.44f / logo::kCols, r.h * 0.17f / logo::kRows));
  if (cell < 3) {  // too small for the horizon and rings
    const float h = std::min(r.h * 0.6f, r.w * 0.6f / logo::kAspect);
    logo::draw(c, r.x + (r.w - h * logo::kAspect) / 2, r.y + (r.h - h) / 2, h, t.dark ? p.pearl : p.ink, p.teal);
    return false;
  }
  const float mark_w = cell * logo::kCols, mark_h = cell * logo::kRows;
  const float cx = r.x + r.w / 2, cy = r.y + r.h * 0.46f;
  const float mark_x = std::round(cx - mark_w / 2), mark_y = std::round(cy - mark_h / 2);
  const float fade = smooth(age / 0.9f);

  // Sparse stars: a few dozen tiny dots, twinkling slowly, kept away from the wordmark.
  for (int i = 0; i < 42; ++i) {
    const float x = r.x + noise(i, 11) * r.w, y = r.y + noise(i, 23) * r.h;
    if (std::fabs(x - cx) < mark_w * 0.62f && std::fabs(y - cy) < mark_h * 1.5f) continue;
    const float twinkle = 0.35f + 0.65f * (0.5f + 0.5f * std::sin(age * 0.7f + noise(i, 37) * 6.28f));
    dot(c, x, y, noise(i, 41) > 0.8f ? 3 : 2, aurora(p, noise(i, 43)).alpha(0.5f * fade * twinkle));
  }

  // Dotted orbit rings around the wordmark, turning very slowly.
  for (int ring = 0; ring < 3; ++ring) {
    const float rx = mark_w * (0.62f + ring * 0.16f), ry = mark_h * (1.35f + ring * 0.55f);
    if (rx > r.w * 0.52f || ry > r.h * 0.52f) continue;
    const int dots = 56 + ring * 16;
    const float phase = age * (0.02f + ring * 0.008f) * (ring % 2 ? -1 : 1);
    for (int i = 0; i < dots; ++i) {
      const float a = phase + i * 2 * kPi / dots;
      const float x = cx + std::cos(a) * rx, y = cy + std::sin(a) * ry;
      if (x < r.x + 2 || x > r.x + r.w - 2 || y < r.y + 2 || y > r.y + r.h - 2) continue;
      const float u = 0.5f + 0.5f * std::cos(a);
      dot(c, x, y, ring == 0 ? 3 : 2, aurora(p, u).alpha((0.55f - ring * 0.14f) * fade));
    }
  }

  // The horizon: a thin aurora line under the wordmark, growing out from the center.
  const float horizon_w = mark_w * 1.24f, grown = ease_out(std::clamp(age / 1.1f, 0.f, 1.f));
  const float horizon_y = std::round(mark_y + mark_h + cell * 1.1f);
  const int segments = 48;
  for (int i = 0; i < segments; ++i) {
    const float u = (i + 0.5f) / segments;
    if (std::fabs(u - 0.5f) * 2 > grown) continue;
    const float x = cx - horizon_w / 2 + u * horizon_w;
    const float edge = 1 - std::pow(std::fabs(u - 0.5f) * 2, 3);
    c.rect({std::round(x), horizon_y, std::ceil(horizon_w / segments), 2}, aurora(p, u).alpha(0.9f * edge * fade));
  }

  // The wordmark itself: each letter rises a little and fades in, then rests in pearl (or ink).
  const Color face = t.dark ? p.pearl : p.ink;
  for (int ly = 0; ly < logo::kRows; ++ly) {
    for (int lx = 0; lx < logo::kCols; ++lx) {
      if (!logo::ink(lx, ly)) continue;
      const int n = std::max(0, logo::letter(lx));
      const float since = age - (0.25f + n * 0.09f);
      if (since <= 0) continue;
      const float e = ease_out(std::clamp(since / kRise, 0.f, 1.f));
      const float bx = mark_x + lx * cell, by = mark_y + ly * cell + cell * 1.2f * (1 - e);
      c.rect({bx, by, cell - (cell >= 5 ? 1 : 0), cell - (cell >= 5 ? 1 : 0)}, (logo::bar(lx, ly) ? p.teal : face).alpha(e));
    }
  }
  return age < kDone;  // after that the rings keep turning, at the caller's slower pace
}

void wave(Canvas& c, Rect r, float time, const Theme& t) {
  // Working: five orbit dots rising and falling in turn over a faint horizon line.
  const Palette p = palette(t);
  constexpr int kCount = 5;
  const float size = std::floor(std::min(r.h * 0.3f, r.w / (kCount * 1.6f)));
  if (size < 2) return;
  const float gap = std::max(2.f, std::floor(size * 0.9f));
  const float total = kCount * size + (kCount - 1) * gap;
  const float x0 = r.x + (r.w - total) / 2, mid = r.y + r.h / 2;
  c.rect({std::round(x0 - gap), std::round(mid), total + gap * 2, 1}, mix(t.bg, t.line, 0.8f));
  for (int i = 0; i < kCount; ++i) {
    const float level = std::sin(time * 2.6f - i * 0.85f);
    const float x = x0 + i * (size + gap) + size / 2;
    const float y = mid - level * r.h * 0.3f;
    dot(c, x, y, size, aurora(p, static_cast<float>(i) / (kCount - 1)).alpha(0.55f + 0.45f * (0.5f + 0.5f * level)));
  }
}

void meter(Canvas& c, Rect r, float value, int count, const Theme& t, Color on) {
  // A thin gradient line: filled in aurora up to the value, faint beyond it.
  if (count <= 0) return;
  const Palette p = palette(t);
  const float y = std::round(r.y + r.h / 2);
  const float filled = std::clamp(value, 0.f, 1.f);
  const int segments = std::max(count * 4, 24);
  for (int i = 0; i < segments; ++i) {
    const float u = (i + 0.5f) / segments;
    const float x = r.x + u * r.w;
    const float w = std::ceil(r.w / segments);
    if (u <= filled) {
      c.rect({std::round(x - w / 2), y - 1, w, 3}, mix(aurora(p, u), on, 0.35f));
    } else {
      c.rect({std::round(x - w / 2), y, w, 1}, mix(t.bg, t.line, 0.9f));
    }
  }
  // A small dot riding the fill edge.
  if (filled > 0 && filled < 1) dot(c, r.x + filled * r.w, y, 5, on);
}

}  // namespace ax::ui::blocks
