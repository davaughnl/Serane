#include "axtui/image.hpp"

#include <cmath>

namespace axtui {

const Bitmap& Picture::at(int w, int h) {
  if ((w == full_.w && h == full_.h) || full_.empty()) return full_;
  // A huge copy would take too much memory, and the canvas can enlarge it smoothly too.
  if (w > full_.w && h > full_.h && static_cast<double>(w) * h > 16e6) return full_;
  if (scaled_.w != w || scaled_.h != h) scaled_ = resized(full_, w, h);
  return scaled_;
}

Node image(std::shared_ptr<Picture> picture, float width, float height, bool cover, float radius) {
  return custom(width, height, [picture = std::move(picture), cover, radius](Paint& p, Rect r) {
    if (!picture || picture->full().empty() || r.w < 1 || r.h < 1) return;
    const float sx = r.w / picture->full().w, sy = r.h / picture->full().h;
    const float k = cover ? std::max(sx, sy) : std::min(sx, sy);
    const int w = std::max(1, static_cast<int>(std::lround(picture->full().w * k)));
    const int h = std::max(1, static_cast<int>(std::lround(picture->full().h * k)));
    if (w > 16384 || h > 16384) return;
    const Rect at{std::round(r.x + (r.w - w) / 2), std::round(r.y + (r.h - h) / 2), static_cast<float>(w), static_cast<float>(h)};
    p.canvas.push_clip(r);
    p.canvas.image(picture->at(w, h), at, cover ? 0 : radius);
    p.canvas.pop_clip();
  });
}

}  // namespace axtui
