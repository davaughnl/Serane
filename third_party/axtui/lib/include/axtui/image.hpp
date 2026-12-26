// Pictures from files: PNG, JPEG, GIF (its first frame), HEIC and whatever else the system can read.
#pragma once
#include <memory>
#include <string>

#include "axtui/node.hpp"

namespace axtui {

// Returns an empty bitmap if it can't be read. Larger pictures are shrunk while they're
// read, so neither side is longer than `max_side`.
Bitmap load_image(const std::string& path, int max_side = 2048);

// Keeps its last drawn size, so drawing it again is quick. It has to be shared between frames.
class Picture {
 public:
  explicit Picture(Bitmap b) : full_(std::move(b)) {}
  const Bitmap& full() const { return full_; }
  const Bitmap& at(int w, int h);

 private:
  Bitmap full_, scaled_;
};

// As large as fits, in the middle. With `cover`, it fills the area and its edges may be
// cut off (it can't have round corners then).
Node image(std::shared_ptr<Picture> picture, float width = -1, float height = -1, bool cover = false, float radius = 0);

}  // namespace axtui
