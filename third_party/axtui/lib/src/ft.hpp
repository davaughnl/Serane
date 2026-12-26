// Text through FreeType (drawing), HarfBuzz (shaping: ligatures, kerning, combining marks) and
// Fontconfig (finding fonts, and others for characters a font lacks). Shared by the portable
// Font and Face (font_freetype.cpp, face_freetype.cpp); Core Text does all this on macOS.
#pragma once
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "axtui/canvas.hpp"

namespace axtui::ft {

// A font file, and how to make it look like the style asked for when it has none of its own.
struct FontRef {
  std::string path;
  int index = 0;
  bool embolden = false, slant = false;  // synthetic bold and italic
  bool operator<(const FontRef& o) const;
};

// The installed font for a family (an empty family: "monospace" or "serif"). With `exact`,
// nothing unless that family is really installed: Fontconfig would otherwise substitute one.
std::optional<FontRef> find(const std::string& family, bool bold, bool italic, bool mono, bool exact);

class Sized;  // a font at a size

// Glyphs placed along a line, from its start on the baseline, in pixels.
struct Placed {
  std::shared_ptr<Sized> font;
  unsigned glyph = 0;
  float x = 0, y = 0;
};
struct Run {
  std::vector<Placed> glyphs;
  float advance = 0;
};

struct Metrics {
  float ascent = 0, descent = 0, cap_height = 0, x_height = 0;
};
Metrics metrics(const FontRef& font, float px);
// The family and style, as "DejaVu Sans Mono Bold".
std::string full_name(const FontRef& font);

// Shapes text in `font` at `px` pixels, using other fonts for characters it has no glyph for.
Run shape(std::string_view text, const FontRef& font, float px, bool bold, bool italic);

// Draws a run into a glyph image w by h, with the run's start `x` pixels in from the left and
// its baseline `baseline` pixels down from the top. Coverage, or premultiplied RGBA when any
// glyph has colours of its own (emoji). The caller sets the glyph's left and top.
Glyph rasterize(const Run& run, int w, int h, float x, int baseline);

}  // namespace axtui::ft
