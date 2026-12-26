// Font through FreeType, HarfBuzz and Fontconfig (see ft.hpp): Linux, and anywhere without Core Text.
#include <algorithm>
#include <cmath>
#include <map>
#include <unordered_map>

#include "axtui/font.hpp"
#include "axtui/text.hpp"
#include "ft.hpp"

namespace axtui {

struct Font::Impl {
  ft::FontRef regular, bold;
  float advance = 8, size = 13, ascent = 10, descent = 3;
  float spacing = 1.65f;
  std::string asked;  // the name it was opened with
  std::unordered_map<std::string, Glyph> cache;
  std::map<int, std::unique_ptr<Font>> sizes;

  Glyph render(std::string_view cluster, int cols, bool want_bold) {
    const ft::Run run = ft::shape(cluster, want_bold ? bold : regular, size, want_bold, false);
    const double room = cols * advance;
    // A fallback font can be wider than its columns: draw it smaller. Otherwise centre it.
    if (run.advance > room + 0.5 && run.advance > 0) {
      const float k = static_cast<float>(room / run.advance);
      const ft::Run small = ft::shape(cluster, want_bold ? bold : regular, size * k, want_bold, false);
      return place(small, room);
    }
    return place(run, room);
  }

  Glyph place(const ft::Run& run, double room) {
    const int pad = 2;
    const int w = static_cast<int>(std::ceil(room)) + pad * 2;
    const int top = static_cast<int>(std::ceil(ascent)) + pad;  // the baseline, down from the top
    const int h = top + static_cast<int>(std::ceil(descent)) + pad;
    Glyph g = ft::rasterize(run, w, h, static_cast<float>(pad + (room - run.advance) / 2), top);
    g.left = -pad;
    g.top = top;
    return g;
  }
};

Font::Font(const std::string& name, float advance, float spacing) : p_(new Impl) {
  p_->asked = name;
  p_->spacing = spacing;
  p_->advance = std::max(4.f, std::round(advance));
  // An unknown name uses the system's monospaced font, as on macOS.
  std::optional<ft::FontRef> found = ft::find(name, false, false, true, true);
  const std::string family = found ? name : "";
  if (!found) found = ft::find("", false, false, true, false);
  if (found) p_->regular = *found;
  std::optional<ft::FontRef> heavy = ft::find(family, true, false, true, false);
  p_->bold = heavy ? *heavy : p_->regular;
  if (!heavy) p_->bold.embolden = true;
  // The size whose 'M' is `advance` wide.
  const float m = ft::shape("M", p_->regular, 100, false, false).advance;
  if (m > 0) p_->size = p_->advance / m * 100;
  const ft::Metrics mt = ft::metrics(p_->regular, p_->size);
  p_->ascent = mt.ascent;
  p_->descent = mt.descent;
}

Font::~Font() = default;

Font& Font::scaled(float scale) {
  const int advance = static_cast<int>(std::clamp(std::round(p_->advance * scale), 4.f, 400.f));
  if (!(scale > 0) || advance == static_cast<int>(p_->advance)) return *this;
  auto& f = p_->sizes[advance];
  // Large text needs less space between its lines.
  if (!f) f = std::make_unique<Font>(p_->asked, static_cast<float>(advance), advance > p_->advance * 1.3f ? 1.3f : p_->spacing);
  return *f;
}

float Font::advance() const { return p_->advance; }
float Font::size() const { return p_->size; }
float Font::line_height() const { return std::round(p_->size * p_->spacing); }
std::string Font::name() const { return ft::full_name(p_->regular); }

const Glyph& Font::glyph(std::string_view cluster, int cols, bool bold) {
  std::string key(cluster);
  key.push_back(bold ? 'b' : 'r');
  auto it = p_->cache.find(key);
  if (it != p_->cache.end()) return it->second;
  if (p_->cache.size() > 4096) p_->cache.clear();  // keeps memory small with unusual text
  return p_->cache.emplace(std::move(key), p_->render(cluster, cols, bold)).first->second;
}

float Font::draw(Canvas& c, std::string_view s, float x, float y, Color color, bool bold) {
  const float start = x;
  const float text_h = p_->ascent + p_->descent;
  const int baseline = static_cast<int>(std::lround(y + (line_height() - text_h) / 2 + p_->ascent));
  for (size_t i = 0; i < s.size();) {
    Cluster cl = next_cluster(s, i);
    const float w = cl.cols * p_->advance;
    if (cl.bytes != " " && !c.clipped_out({x - 2, y, w + 4, line_height()}))
      c.glyph(glyph(cl.bytes, cl.cols, bold), static_cast<int>(std::lround(x)), baseline, color);
    x += w;
  }
  return x - start;
}

}  // namespace axtui
