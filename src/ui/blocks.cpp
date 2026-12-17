#include "ui/blocks.hpp"

#include <algorithm>
#include <cmath>

#include "axtui/widgets.hpp"
#include "ui/logo.hpp"

using namespace axtui;

namespace ax::ui::blocks {

namespace {
constexpr float kGrow = 0.75f;    // seconds a bar takes to grow down to its length
constexpr float kDrop = 0.42f;    // and a letter of the wordmark to drop into place
constexpr float kDone = 2.2f;     // everything has landed by now
constexpr float kSettle = 1.5f;   // seconds after landing over which the bars come alive

float ease_out(float t) { return 1 - (1 - t) * (1 - t) * (1 - t); }
float smooth(float t) {
  t = std::clamp(t, 0.f, 1.f);
  return t * t * (3 - 2 * t);
}

// A thing's own slow clock: which step it's on, how far into it (seconds), and how far it has turned to the next.
struct Tick {
  int step;
  float into, turn;
};
Tick tick(int x, int y, float t, float shortest, float longest) {
  const float period = shortest + (longest - shortest) * noise(x, y);
  const float s = t / period + noise(x, y + 1);
  const float f = s - std::floor(s);
  return {static_cast<int>(std::floor(s)), f * period, smooth((f - 0.8f) / 0.2f)};
}

// A colour dealt from the palette: mostly yellow, red and blue, now and then pink, cream or a dark gap.
Color deal(const Palette& p, float n) {
  const Color bag[] = {p.yellow, p.red, p.blue, p.yellow, p.red, p.blue, p.yellow, p.red, p.blue, p.pink, p.cream, p.ink};
  return bag[std::min(11, static_cast<int>(n * 12))];
}

// The bars hanging from the top, one a column, each a stack of flat segments.
struct Bars {
  int cols, rows;     // in blocks
  int mark_x0, mark_x1, mark_row;  // the columns over the wordmark, and the row it starts at

  // How far a bar hangs at rest, in blocks: short over the middle, long at the sides, ragged between neighbours.
  float rest(int x) const {
    const float u = (x + 0.5f) / cols, side = std::fabs(u - 0.5f) * 2;
    const float d = 0.18f + 0.78f * std::pow(side, 1.6f) + 0.34f * (noise(x, 3) - 0.5f) + 0.06f * std::sin(x * 1.9f);
    return std::clamp(d * rows, 1.f, limit(x));
  }
  float limit(int x) const {
    const bool over_mark = x >= mark_x0 - 1 && x <= mark_x1 + 1;
    return static_cast<float>(over_mark ? mark_row - 1 : rows);
  }

  // Segment `i` of bar `x`: how many blocks tall it is, and its colour on colour-step `deal_step`.
  int height(int x, int i) const {
    const int heights[] = {1, 1, 2, 2, 2, 3, 3, 4, 5};
    return heights[std::min(8, static_cast<int>(noise(x * 7 + i, 41) * 9))];
  }
  Color color(int x, int i, const Palette& p, int deal_step) const {
    // Never the same as the segment above it, so every boundary shows.
    const auto pick = [&](int j, int s) { return std::min(11, static_cast<int>(noise(x * 13 + j, 43 + s * 97) * 12)); };
    int k = pick(i, deal_step);
    if (i > 0 && k % 3 == pick(i - 1, deal_step) % 3 && k < 9) k = (k + 1) % 9;
    return deal(p, (k + 0.5f) / 12);
  }
  // While alive some segments change colour now and then: the new one wipes down from the top, so
  // every block stays a real palette colour. `wiped` is how far down the new colour has come, 0 to 1.
  struct Look {
    Color now, next;
    float wiped;
  };
  Look look(int x, int i, const Palette& p, float alive) const {
    if (alive <= 0 || noise(x * 5 + i, 61) > 0.38f) return {color(x, i, p, 0), {}, 0};
    const Tick k = tick(x * 5 + i, 63, alive, 5.f, 13.f);
    return {color(x, i, p, k.step), color(x, i, p, k.step + 1), k.turn};
  }

  // Its length while alive: it breathes a block or two, keeps coming back to rest, and reaches for the mouse.
  float length(int x, float alive, float amount, float reach) const {
    float d = rest(x);
    if (alive > 0) {
      const Tick k = tick(x, 71, alive, 3.5f, 9.f);
      const auto off = [&](int n) -> float {
        return n % 3 == 0 ? 0.f : std::round((noise(x + n * 11, 73) - 0.5f) * 4);
      };
      d += amount * (off(k.step) + (off(k.step + 1) - off(k.step)) * k.turn);
    }
    return std::clamp(d + reach, 1.f, limit(x));
  }
};

// Now and then a block lets go of the end of a bar, falls a few rows and fades.
void drips(Canvas& c, const Bars& bars, const Palette& p, float left, float top, float step, float alive) {
  for (int x = 0; x < bars.cols; ++x) {
    if (noise(x, 401) > 0.22f) continue;
    const Tick k = tick(x, 403, alive, 5.f, 12.f);
    constexpr float kFall = 1.6f;
    if (k.into > kFall || k.step < 1) continue;
    const float end = std::floor(bars.rest(x));
    const float room = std::min(4.f, bars.limit(x) - end - 0.5f);
    if (room < 1) continue;
    const float f = k.into / kFall;
    int i = 0;
    for (float y = 0; y + bars.height(x, i) < end; y += bars.height(x, i), ++i) {}
    // It falls whole, in full colour, and shrinks away at the end.
    const float size = std::round(step * std::min(1.f, (1 - f) * 4));
    if (size < 2) continue;
    const float y = std::round(top + (end + 0.4f + f * f * room) * step);
    c.rect({std::round(left + x * step + (step - size) / 2), y, size, size}, bars.color(x, i, p, 0));
  }
}
}  // namespace

Palette palette(const Theme& t) {
  if (t.dark)
    return {rgb(0x1d1e33), rgb(0xffcb1f), rgb(0xff4127), rgb(0x3f66ff), rgb(0xff8fb6), rgb(0xf6f0e4), rgb(0x22a35f)};
  return {rgb(0x17171f), rgb(0xffbf00), rgb(0xf23a1d), rgb(0x2c55f0), rgb(0xff86ad), rgb(0xe6dfd2), rgb(0x168a4c)};
}

void tint(Theme& t) {
  const Palette p = palette(t);
  t.blue = t.dark ? mix(p.blue, rgb(0xffffff), 0.28f) : p.blue;
  t.red = p.red;
  t.amber = t.dark ? p.yellow : rgb(0xb27d00);
  t.green = t.dark ? rgb(0x4fd48a) : p.green;
}

Color brand(const Theme& t) { return palette(t).yellow; }

void block(Canvas& c, float x, float y, float size, Color color) {
  const float gap = size >= 5 ? 1 : 0;
  c.rect({std::round(x), std::round(y), size - gap, size - gap}, color);
}

bool splash(Canvas& c, Rect r, const Theme& t, float age, float mouse_x, float mouse_y) {
  const Palette p = palette(t);
  // The wordmark takes about two fifths of the width, in solid blocks.
  const float cell = std::floor(std::min(r.w * 0.42f / logo::kCols, r.h * 0.16f / logo::kRows));
  if (cell < 3) {  // too small for bars
    const float h = std::min(r.h * 0.6f, r.w * 0.6f / logo::kAspect);
    logo::draw(c, r.x + (r.w - h * logo::kAspect) / 2, r.y + (r.h - h) / 2, h, brand(t));
    return false;
  }
  // Thick bars: a few dozen across, square blocks.
  const float step = std::max(cell * 1.5f, std::floor(std::max(r.w / 38, r.h / 20)));
  const int cols = static_cast<int>(std::ceil(r.w / step)), rows = static_cast<int>(r.h / step);
  const float left = std::floor(r.x + (r.w - cols * step) / 2), top = r.y;
  const float mark_w = cell * logo::kCols, mark_h = cell * logo::kRows;
  const float mark_x = std::round(r.x + (r.w - mark_w) / 2);
  const float mark_y = std::round(r.y + r.h - mark_h - std::max(step * 0.8f, r.h * 0.12f));
  const Bars bars{cols, rows, static_cast<int>((mark_x - left) / step), static_cast<int>((mark_x + mark_w - left) / step),
                  static_cast<int>((mark_y - top) / step)};

  const float alive = std::max(0.f, age - kDone), amount = smooth(alive / kSettle);
  const bool mouse_in = mouse_x >= r.x && mouse_x < r.x + r.w && mouse_y >= r.y && mouse_y < r.y + r.h;
  if (alive > 0) drips(c, bars, p, left, top, step, alive);

  for (int x = 0; x < cols; ++x) {
    // Each bar grows down from the top, a little out of step with its neighbours.
    const float at = 0.05f + noise(x, 9) * 0.55f;
    const float grown = ease_out(std::clamp((age - at) / kGrow, 0.f, 1.f));
    if (grown <= 0) continue;
    const float cx = left + x * step;
    float reach = 0;
    if (mouse_in && age > 1) {
      const float close = std::max(0.f, 1 - std::fabs(cx + step / 2 - mouse_x) / (step * 2.5f));
      const float want = std::clamp((mouse_y - top) / step - bars.rest(x), 0.f, 3.f);
      reach = smooth(close) * want * std::min(1.f, age - 1);
    }
    const float len = bars.length(x, alive, amount, reach) * grown;
    const float x0 = std::round(cx), x1 = std::round(cx + step);
    float y = 0;
    for (int i = 0; y < len; y += bars.height(x, i), ++i) {
      const float y0 = std::round(top + y * step), y1 = std::round(top + std::min(len, y + bars.height(x, i)) * step);
      if (y1 <= y0) continue;
      const Bars::Look look = bars.look(x, i, p, alive);
      const float split = std::round(y0 + (y1 - y0) * look.wiped);
      if (split > y0) c.rect({x0, y0, x1 - x0, split - y0}, look.next);
      if (y1 > split) c.rect({x0, split, x1 - x0, y1 - split}, look.now);
    }
  }

  // The wordmark: each letter drops in, flashing a colour, then settles to cream with a hard red shadow.
  const Color letter_flash[] = {p.yellow, p.red, p.blue, p.pink, p.yellow, p.red, p.blue};
  const Color face = t.dark ? p.cream : p.ink;
  const float shadow = std::max(1.f, std::round(cell * 0.34f));
  for (int pass = 0; pass < 2; ++pass) {
    for (int ly = 0; ly < logo::kRows; ++ly) {
      for (int lx = 0; lx < logo::kCols; ++lx) {
        if (!logo::ink(lx, ly)) continue;
        const int n = std::max(0, logo::letter(lx));
        const float since = age - (0.7f + n * 0.12f);
        if (since <= 0) continue;
        const float e = ease_out(std::min(1.f, since / kDrop));
        const float drop = cell * 4 * (1 - e);
        const float flash = std::clamp(1 - (since - kDrop) / 0.45f, 0.f, 1.f);
        const float bx = mark_x + lx * cell, by = mark_y + ly * cell - drop;
        if (pass == 0) {
          c.rect({bx + shadow, by + shadow, cell, cell}, p.red.alpha(std::min(1.f, e * 2)));
        } else {
          c.rect({bx, by, cell, cell}, mix(face, letter_flash[n % logo::kLetters], flash).alpha(std::min(1.f, e * 2)));
        }
      }
    }
  }
  return age < kDone;  // after that the bars keep drifting, at the caller's slower pace
}

void wave(Canvas& c, Rect r, float time, const Theme& t) {
  const Palette p = palette(t);
  const Color colors[] = {p.yellow, p.red, p.blue, p.pink, p.yellow};
  constexpr int kCount = 5;
  const float w = std::floor(std::min(r.h * 0.34f, r.w / (kCount * 1.3f)));
  if (w < 2) return;
  const float gap = std::max(1.f, std::floor(w * 0.3f));
  const float x0 = std::round(r.x + (r.w - kCount * w - (kCount - 1) * gap) / 2);
  const float base = std::round(r.y + r.h * 0.86f), tall = std::floor(r.h * 0.72f);
  for (int i = 0; i < kCount; ++i) {
    const float level = 0.5f + 0.5f * std::sin(time * 4.2f - i * 0.9f) * std::sin(time * 1.3f + i * 2.1f);
    const float h = std::max(w, std::round(w + level * (tall - w)));
    c.rect({x0 + i * (w + gap), base - h, w, h}, colors[i]);
  }
}

void meter(Canvas& c, Rect r, float value, int count, const Theme& t, Color on) {
  if (count <= 0) return;
  const float size = std::floor(std::min(r.h * 0.42f, r.w / (count * 1.4f)));
  if (size < 2) return;
  const float gap = std::max(1.f, std::floor(size * 0.4f));
  const float y = std::round(r.y + (r.h - size) / 2);
  const float full = std::clamp(value, 0.f, 1.f) * count;
  for (int i = 0; i < count; ++i) {
    const float k = std::clamp(full - i, 0.f, 1.f);
    const Rect b{std::round(r.x) + i * (size + gap), y, size, size};
    c.rect(b, mix(t.bg, t.line, 0.9f));
    if (k > 0) c.rect(b, on.alpha(0.35f + 0.65f * k));
  }
}

}  // namespace ax::ui::blocks
