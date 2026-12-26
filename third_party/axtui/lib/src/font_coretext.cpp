#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>

#include <cmath>
#include <map>
#include <unordered_map>

#include "axtui/font.hpp"
#include "axtui/text.hpp"

namespace axtui {

namespace {
template <class T>
struct Ref {  // owns a Core Foundation object
  T v = nullptr;
  Ref() = default;
  explicit Ref(T x) : v(x) {}
  ~Ref() { if (v) CFRelease(v); }
  Ref(const Ref&) = delete;
  Ref& operator=(const Ref&) = delete;
  void reset(T x) {
    if (v) CFRelease(v);
    v = x;
  }
};

CTFontRef open_font(const std::string& name, CGFloat size) {
  if (!name.empty()) {
    Ref<CFStringRef> n(CFStringCreateWithCString(nullptr, name.c_str(), kCFStringEncodingUTF8));
    if (n.v) {
      // Core Text quietly substitutes another font for a name it doesn't know.
      CTFontRef f = CTFontCreateWithName(n.v, size, nullptr);
      Ref<CFStringRef> family(CTFontCopyFamilyName(f)), ps(CTFontCopyPostScriptName(f)), full(CTFontCopyFullName(f));
      for (CFStringRef have : {family.v, ps.v, full.v})
        if (have && CFStringCompare(have, n.v, kCFCompareCaseInsensitive) == kCFCompareEqualTo) return f;
      CFRelease(f);
    }
  }
  CTFontRef f = CTFontCreateWithName(CFSTR(".AppleSystemUIFontMonospaced-Regular"), size, nullptr);
  if (CTFontGetSymbolicTraits(f) & kCTFontMonoSpaceTrait) return f;
  CFRelease(f);
  return CTFontCreateWithName(CFSTR("Menlo-Regular"), size, nullptr);
}

CGFloat m_advance(CTFontRef f) {
  UniChar ch = 'M';
  CGGlyph g = 0;
  CTFontGetGlyphsForCharacters(f, &ch, &g, 1);
  return CTFontGetAdvancesForGlyphs(f, kCTFontOrientationHorizontal, &g, nullptr, 1);
}
}  // namespace

struct Font::Impl {
  Ref<CTFontRef> regular, bold;
  float advance = 8, size = 13, ascent = 10, descent = 3;
  float spacing = 1.65f;
  std::string asked;  // the name it was opened with
  std::unordered_map<std::string, Glyph> cache;
  std::map<int, std::unique_ptr<Font>> sizes;

  Glyph render(std::string_view cluster, int cols, bool want_bold) {
    Glyph out;
    Ref<CFStringRef> str(CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(cluster.data()),
                                                 static_cast<CFIndex>(cluster.size()), kCFStringEncodingUTF8, false));
    Ref<CGColorSpaceRef> space(CGColorSpaceCreateWithName(kCGColorSpaceSRGB));
    const CGFloat white[] = {1, 1, 1, 1};
    Ref<CGColorRef> color(CGColorCreate(space.v, white));
    if (!str.v || !color.v) return out;
    const void* keys[] = {kCTFontAttributeName, kCTForegroundColorAttributeName};
    const void* values[] = {want_bold ? bold.v : regular.v, color.v};
    Ref<CFDictionaryRef> attrs(CFDictionaryCreate(nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks));
    Ref<CFAttributedStringRef> text(CFAttributedStringCreate(nullptr, str.v, attrs.v));
    Ref<CTLineRef> line(CTLineCreateWithAttributedString(text.v));
    const double natural = CTLineGetTypographicBounds(line.v, nullptr, nullptr, nullptr);
    const double room = cols * advance;
    // A fallback font can be wider than its columns: shrink it. Otherwise centre it.
    const double scale = natural > room + 0.5 ? room / natural : 1;
    const double shift = (room - natural * scale) / 2;

    const int pad = 2;
    const int w = static_cast<int>(std::ceil(room)) + pad * 2;
    const int h = static_cast<int>(std::ceil(ascent) + std::ceil(descent)) + pad * 2;
    const int base = static_cast<int>(std::ceil(descent)) + pad;  // up from the bottom
    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4, 0);
    Ref<CGContextRef> ctx(CGBitmapContextCreate(rgba.data(), w, h, 8, static_cast<size_t>(w) * 4, space.v,
                                                static_cast<uint32_t>(kCGImageAlphaPremultipliedLast) |
                                                    static_cast<uint32_t>(kCGBitmapByteOrder32Big)));
    if (!ctx.v) return out;
    CGContextSetShouldAntialias(ctx.v, true);
    CGContextSetShouldSmoothFonts(ctx.v, false);
    CGContextTranslateCTM(ctx.v, pad + shift, base);
    CGContextScaleCTM(ctx.v, scale, scale);
    CGContextSetTextPosition(ctx.v, 0, 0);
    CTLineDraw(line.v, ctx.v);
    CGContextFlush(ctx.v);

    out.w = w;
    out.h = h;
    out.left = -pad;
    out.top = h - base;
    for (size_t i = 0; i < rgba.size() && !out.color; i += 4)
      out.color = std::abs(rgba[i] - rgba[i + 3]) > 8 || std::abs(rgba[i + 2] - rgba[i + 3]) > 8;
    if (out.color) {
      out.data = std::move(rgba);
    } else {
      out.data.resize(static_cast<size_t>(w) * h);
      for (size_t i = 0; i < out.data.size(); ++i) out.data[i] = rgba[i * 4 + 3];
    }
    return out;
  }
};

Font::Font(const std::string& name, float advance, float spacing) : p_(new Impl) {
  p_->asked = name;
  p_->spacing = spacing;
  p_->advance = std::max(4.f, std::round(advance));
  {
    Ref<CTFontRef> probe(open_font(name, 100));
    p_->size = static_cast<float>(p_->advance / m_advance(probe.v) * 100);
  }
  p_->regular.reset(open_font(name, p_->size));
  p_->bold.reset(CTFontCreateCopyWithSymbolicTraits(p_->regular.v, p_->size, nullptr, kCTFontBoldTrait, kCTFontBoldTrait));
  if (!p_->bold.v) p_->bold.reset(static_cast<CTFontRef>(CFRetain(p_->regular.v)));
  p_->ascent = static_cast<float>(CTFontGetAscent(p_->regular.v));
  p_->descent = static_cast<float>(CTFontGetDescent(p_->regular.v));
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

std::string Font::name() const {
  Ref<CFStringRef> n(CTFontCopyFullName(p_->regular.v));
  char buf[256] = "";
  CFStringGetCString(n.v, buf, sizeof buf, kCFStringEncodingUTF8);
  return buf;
}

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
