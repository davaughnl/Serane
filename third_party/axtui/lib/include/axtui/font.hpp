// A monospaced font. Glyphs are drawn once and kept.
#pragma once
#include <memory>
#include <string>
#include <string_view>

#include "axtui/canvas.hpp"

namespace axtui {

class Font {
 public:
  // Picks the size whose characters are `advance` pixels wide, to match the terminal's
  // own text. An empty or unknown name uses the system's monospaced font.
  Font(const std::string& name, float advance, float spacing = 1.65f);  // between lines
  ~Font();
  Font(const Font&) = delete;
  Font& operator=(const Font&) = delete;

  const Glyph& glyph(std::string_view cluster, int cols, bool bold);
  // Draws `s` from the top-left of a line and returns its width.
  float draw(Canvas& c, std::string_view s, float x, float y, Color color, bool bold = false);

  // The same font, this many times larger. It's kept, so this is cheap to call again.
  Font& scaled(float scale);

  float advance() const;
  float size() const;
  float line_height() const;
  std::string name() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> p_;
};

}  // namespace axtui
