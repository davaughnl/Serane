#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>

#include <cmath>
#include <optional>
#include <unordered_map>

#include "axtui/face.hpp"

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

std::string to_string(CFStringRef s) {
  if (!s) return "";
  char buf[256] = "";
  CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8);
  return buf;
}

// Core Text quietly substitutes another font for a name it doesn't know, so check.
CTFontRef open_family(const std::string& family, CGFloat px) {
  Ref<CFStringRef> n(CFStringCreateWithCString(nullptr, family.c_str(), kCFStringEncodingUTF8));
  if (!n.v) return nullptr;
  CTFontRef f = CTFontCreateWithName(n.v, px, nullptr);
  Ref<CFStringRef> fam(CTFontCopyFamilyName(f)), ps(CTFontCopyPostScriptName(f)), full(CTFontCopyFullName(f));
  for (CFStringRef have : {fam.v, ps.v, full.v})
    if (have && CFStringCompare(have, n.v, kCFCompareCaseInsensitive) == kCFCompareEqualTo) return f;
  CFRelease(f);
  return nullptr;
}
}  // namespace

struct Face::Impl {
  Ref<CTFontRef> font;
  Ref<CGColorSpaceRef> space{CGColorSpaceCreateWithName(kCGColorSpaceSRGB)};
  Ref<CGColorRef> white;
  Ref<CFDictionaryRef> attrs;
  float px = 16, ascent = 12, descent = 4, cap = 11, xh = 8;
  FaceStyle style;
  struct Word {
    float advance = 0;
    std::optional<Glyph> glyph;  // drawn when first needed
  };
  std::unordered_map<std::string, Word> words;
  float space_w = -1;

  Ref<CTLineRef> line(std::string_view s) {
    Ref<CFStringRef> str(CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(s.data()),
                                                 static_cast<CFIndex>(s.size()), kCFStringEncodingUTF8, false));
    if (!str.v) return Ref<CTLineRef>();
    Ref<CFAttributedStringRef> text(CFAttributedStringCreate(nullptr, str.v, attrs.v));
    return Ref<CTLineRef>(CTLineCreateWithAttributedString(text.v));
  }

  Word& word(std::string_view s) {
    std::string key(s);
    auto it = words.find(key);
    if (it != words.end()) return it->second;
    if (words.size() > 30000) words.clear();  // keeps memory bounded with very long texts
    Word w;
    Ref<CTLineRef> l = line(s);
    if (l.v) w.advance = static_cast<float>(CTLineGetTypographicBounds(l.v, nullptr, nullptr, nullptr));
    return words.emplace(std::move(key), std::move(w)).first->second;
  }

  Glyph render(std::string_view s, float advance) {
    Glyph out;
    Ref<CTLineRef> l = line(s);
    if (!l.v) return out;
    // Italics and swashes reach past the advance, so leave room on both sides.
    const int pad = static_cast<int>(std::ceil(px * 0.35f)) + 2;
    const int w = static_cast<int>(std::ceil(advance)) + pad * 2;
    const int h = static_cast<int>(std::ceil(ascent) + std::ceil(descent)) + pad * 2;
    const int base = static_cast<int>(std::ceil(descent)) + pad;  // up from the bottom
    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4, 0);
    Ref<CGContextRef> ctx(CGBitmapContextCreate(rgba.data(), w, h, 8, static_cast<size_t>(w) * 4, space.v,
                                                static_cast<uint32_t>(kCGImageAlphaPremultipliedLast) |
                                                    static_cast<uint32_t>(kCGBitmapByteOrder32Big)));
    if (!ctx.v) return out;
    CGContextSetShouldAntialias(ctx.v, true);
    CGContextSetShouldSmoothFonts(ctx.v, false);
    CGContextTranslateCTM(ctx.v, pad, base);
    CGContextSetTextPosition(ctx.v, 0, 0);
    CTLineDraw(l.v, ctx.v);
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

Face::Face(const std::vector<std::string>& families, float px, FaceStyle style) : p_(new Impl) {
  p_->px = std::max(4.f, px);
  p_->style = style;
  for (const std::string& f : families)
    if (CTFontRef font = open_family(f, p_->px)) {
      p_->font.reset(font);
      break;
    }
  if (!p_->font.v) p_->font.reset(CTFontCreateWithName(CFSTR("Times New Roman"), p_->px, nullptr));
  const CTFontSymbolicTraits want = (style.bold ? kCTFontBoldTrait : 0) | (style.italic ? kCTFontItalicTrait : 0);
  if (want) {
    CTFontRef styled = CTFontCreateCopyWithSymbolicTraits(p_->font.v, p_->px, nullptr, want, want);
    if (!styled && style.bold && style.italic)  // some families have no bold italic
      styled = CTFontCreateCopyWithSymbolicTraits(p_->font.v, p_->px, nullptr, kCTFontItalicTrait, kCTFontItalicTrait);
    if (styled) p_->font.reset(styled);
  }
  p_->ascent = static_cast<float>(CTFontGetAscent(p_->font.v));
  p_->descent = static_cast<float>(CTFontGetDescent(p_->font.v));
  p_->cap = static_cast<float>(CTFontGetCapHeight(p_->font.v));
  p_->xh = static_cast<float>(CTFontGetXHeight(p_->font.v));
  const CGFloat white[] = {1, 1, 1, 1};
  p_->white.reset(CGColorCreate(p_->space.v, white));
  const void* keys[] = {kCTFontAttributeName, kCTForegroundColorAttributeName};
  const void* values[] = {p_->font.v, p_->white.v};
  p_->attrs.reset(CFDictionaryCreate(nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                     &kCFTypeDictionaryValueCallBacks));
}

Face::~Face() = default;

float Face::measure(std::string_view s) { return s.empty() ? 0 : p_->word(s).advance; }

float Face::draw(Canvas& c, std::string_view s, float x, float baseline, Color color) {
  if (s.empty()) return 0;
  Impl::Word& w = p_->word(s);
  if (s == " ") return w.advance;
  const Rect box{x - p_->px, baseline - p_->ascent - p_->px, w.advance + p_->px * 2, p_->ascent + p_->descent + p_->px * 2};
  if (c.clipped_out(box)) return w.advance;
  if (!w.glyph) w.glyph = p_->render(s, w.advance);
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

std::string Face::name() const {
  Ref<CFStringRef> n(CTFontCopyFullName(p_->font.v));
  return to_string(n.v);
}

}  // namespace axtui
