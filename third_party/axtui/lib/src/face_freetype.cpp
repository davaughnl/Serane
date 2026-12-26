// Face through FreeType, HarfBuzz and Fontconfig (see ft.hpp): Linux, and anywhere without Core Text.
#include <algorithm>
#include <cmath>
#include <optional>
#include <unordered_map>

#include "axtui/face.hpp"
#include "ft.hpp"

namespace axtui {

struct Face::Impl {
  ft::FontRef font;
  float px = 16, ascent = 12, descent = 4, cap = 11, xh = 8;
  FaceStyle style;
  struct Word {
    float advance = 0;
    ft::Run run;
    std::optional<Glyph> glyph;  // drawn when first needed
  };
  std::unordered_map<std::string, Word> words;
  float space_w = -1;

  Word& word(std::string_view s) {
    std::string key(s);
    auto it = words.find(key);
    if (it != words.end()) return it->second;
    if (words.size() > 30000) words.clear();  // keeps memory bounded with very long texts
    Word w;
    w.run = ft::shape(s, font, px, style.bold, style.italic);
    w.advance = w.run.advance;
    return words.emplace(std::move(key), std::move(w)).first->second;
  }

  Glyph render(const Word& w) {
    // Italics and swashes reach past the advance, so leave room on both sides.
    const int pad = static_cast<int>(std::ceil(px * 0.35f)) + 2;
    const int width = static_cast<int>(std::ceil(w.advance)) + pad * 2;
    const int top = static_cast<int>(std::ceil(ascent)) + pad;  // the baseline, down from the top
    const int h = top + static_cast<int>(std::ceil(descent)) + pad;
    Glyph g = ft::rasterize(w.run, width, h, static_cast<float>(pad), top);
    g.left = -pad;
    g.top = top;
    return g;
  }
};

Face::Face(const std::vector<std::string>& families, float px, FaceStyle style) : p_(new Impl) {
  p_->px = std::max(4.f, px);
  p_->style = style;
  std::optional<ft::FontRef> found;
  for (const std::string& f : families)
    if ((found = ft::find(f, style.bold, style.italic, false, true))) break;
  if (!found) found = ft::find("", style.bold, style.italic, false, false);
  if (found) p_->font = *found;
  const ft::Metrics m = ft::metrics(p_->font, p_->px);
  p_->ascent = m.ascent;
  p_->descent = m.descent;
  p_->cap = m.cap_height;
  p_->xh = m.x_height;
}

Face::~Face() = default;

float Face::measure(std::string_view s) { return s.empty() ? 0 : p_->word(s).advance; }

float Face::draw(Canvas& c, std::string_view s, float x, float baseline, Color color) {
  if (s.empty()) return 0;
  Impl::Word& w = p_->word(s);
  if (s == " ") return w.advance;
  const Rect box{x - p_->px, baseline - p_->ascent - p_->px, w.advance + p_->px * 2, p_->ascent + p_->descent + p_->px * 2};
  if (c.clipped_out(box)) return w.advance;
  if (!w.glyph) w.glyph = p_->render(w);
  c.glyph(*w.glyph, static_cast<int>(std::lround(x)), static_cast<int>(std::lround(baseline)), color);
  return w.advance;
}

float Face::px() const { return p_->px; }
float Face::ascent() const { return p_->ascent; }
float Face::descent() const { return p_->descent; }
float Face::cap_height() const { return p_->cap; }
float Face::x_height() const { return p_->xh; }
float Face::space() {
  if (p_->space_w < 0) p_->space_w = measure(" ");
  return p_->space_w;
}
FaceStyle Face::style() const { return p_->style; }
std::string Face::name() const { return ft::full_name(p_->font); }

}  // namespace axtui
