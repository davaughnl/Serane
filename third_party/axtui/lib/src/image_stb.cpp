// Pictures through stb_image (PNG, JPEG, GIF's first frame, BMP, TGA, PSD): Linux, and anywhere
// without ImageIO.
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_PNM
#define STBI_FAILURE_USERMSG
#include <stb_image.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "axtui/canvas.hpp"
#include "axtui/image.hpp"

namespace axtui {

Bitmap load_image(const std::string& path, int max_side) {
  Bitmap out;
  max_side = std::clamp(max_side, 1, 8192);
  if (path.empty()) return out;
  int w = 0, h = 0, n = 0;
  // Refuse pictures too large to hold before decoding them.
  if (!stbi_info(path.c_str(), &w, &h, &n) || w <= 0 || h <= 0 || static_cast<double>(w) * h > 400e6) return out;
  stbi_uc* px = stbi_load(path.c_str(), &w, &h, &n, 4);
  if (!px) return out;
  Bitmap full;
  full.w = w, full.h = h;
  full.rgba.assign(px, px + static_cast<size_t>(w) * h * 4);
  stbi_image_free(px);
  if (w <= max_side && h <= max_side) return full;
  const double k = static_cast<double>(max_side) / std::max(w, h);
  return resized(full, std::max(1, static_cast<int>(std::lround(w * k))), std::max(1, static_cast<int>(std::lround(h * k))));
}

}  // namespace axtui
