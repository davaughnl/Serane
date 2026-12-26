#include "ft.hpp"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SYNTHESIS_H
#include FT_TRUETYPE_TABLES_H
#include <fontconfig/fontconfig.h>
#include <hb-ft.h>
#include <hb.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <strings.h>
#include <tuple>

#include "axtui/text.hpp"

namespace axtui::ft {

bool FontRef::operator<(const FontRef& o) const {
  return std::tie(path, index, embolden, slant) < std::tie(o.path, o.index, o.embolden, o.slant);
}

class Sized {
 public:
  FontRef ref;
  FT_Face face = nullptr;
  hb_font_t* hb = nullptr;
  float px = 16;
  float scale = 1;  // for fonts of fixed-size pictures (colour emoji): their size to the size asked
  int load_flags = FT_LOAD_COLOR;

  ~Sized() {
    if (hb) hb_font_destroy(hb);
    if (face) FT_Done_Face(face);
  }
};

namespace {

// Fontconfig and FreeType objects aren't safe to share between threads; text is drawn on one,
// but the caches are guarded anyway.
std::recursive_mutex g_mu;

FT_Library library() {
  static FT_Library lib = [] {
    FT_Library l = nullptr;
    FT_Init_FreeType(&l);
    return l;
  }();
  return lib;
}

FcConfig* config() {
  static FcConfig* c = FcInitLoadConfigAndFonts();
  return c;
}

bool names_match(FcPattern* p, const char* object, const std::string& want) {
  FcChar8* s = nullptr;
  for (int i = 0; FcPatternGetString(p, object, i, &s) == FcResultMatch; ++i)
    if (strcasecmp(reinterpret_cast<const char*>(s), want.c_str()) == 0) return true;
  return false;
}

std::optional<FontRef> from_pattern(FcPattern* p, bool bold, bool italic) {
  FcChar8* file = nullptr;
  if (FcPatternGetString(p, FC_FILE, 0, &file) != FcResultMatch || !file) return std::nullopt;
  FontRef f;
  f.path = reinterpret_cast<const char*>(file);
  FcPatternGetInteger(p, FC_INDEX, 0, &f.index);
  // The family has no bold (or italic) of its own: make one. A prepared match reports the weight and slant asked
  // for, and says to embolden or slant the font instead; an unprepared one has the font's own.
  FcBool embolden = FcFalse;
  int weight = FC_WEIGHT_REGULAR, slant = FC_SLANT_ROMAN;
  FcMatrix* matrix = nullptr;
  if (FcPatternGetBool(p, FC_EMBOLDEN, 0, &embolden) != FcResultMatch) {
    FcPatternGetInteger(p, FC_WEIGHT, 0, &weight);
    embolden = weight < FC_WEIGHT_DEMIBOLD;
  }
  FcPatternGetInteger(p, FC_SLANT, 0, &slant);
  f.embolden = bold && embolden;
  f.slant = italic && (slant == FC_SLANT_ROMAN || (FcPatternGetMatrix(p, FC_MATRIX, 0, &matrix) == FcResultMatch &&
                                                   matrix && matrix->xy != 0));
  return f;
}

void add_style(FcPattern* p, bool bold, bool italic) {
  FcPatternAddInteger(p, FC_WEIGHT, bold ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR);
  FcPatternAddInteger(p, FC_SLANT, italic ? FC_SLANT_ITALIC : FC_SLANT_ROMAN);
}

// Shown as pictures by default: the emoji blocks, and a few older symbols. Others, such as ✓ and ☺, stay text.
bool emoji(char32_t c) {
  return (c >= 0x1F000 && c <= 0x1FAFF) || c == 0x2B50 || c == 0x2B55 || (c >= 0x231A && c <= 0x231B) ||
         (c >= 0x23E9 && c <= 0x23EC) || c == 0x23F0 || c == 0x23F3 || c == 0x2705 || c == 0x274C;
}

// A font with a glyph for `c`, for when the one asked for has none.
std::optional<FontRef> covering(char32_t c, bool bold, bool italic) {
  static std::map<std::tuple<char32_t, bool, bool>, std::optional<FontRef>> cache;
  const auto key = std::make_tuple(c, bold, italic);
  if (auto it = cache.find(key); it != cache.end()) return it->second;
  if (cache.size() > 4096) cache.clear();
  std::optional<FontRef> found, last_resort;
  FcPattern* pat = FcPatternCreate();
  FcCharSet* want = FcCharSetCreate();
  FcCharSetAddChar(want, c);
  FcPatternAddCharSet(pat, FC_CHARSET, want);
  if (emoji(c)) {  // in colour, as other programs show them
    FcPatternAddString(pat, FC_FAMILY, reinterpret_cast<const FcChar8*>("emoji"));
    FcPatternAddBool(pat, FC_COLOR, FcTrue);
  }
  add_style(pat, bold, italic);
  FcConfigSubstitute(config(), pat, FcMatchPattern);
  FcDefaultSubstitute(pat);
  FcResult r;
  if (FcFontSet* set = FcFontSort(config(), pat, FcFalse, nullptr, &r)) {
    for (int i = 0; i < set->nfont && !found; ++i) {
      FcCharSet* have = nullptr;
      if (FcPatternGetCharSet(set->fonts[i], FC_CHARSET, 0, &have) != FcResultMatch || !FcCharSetHasChar(have, c)) continue;
      FcPattern* full = FcFontRenderPrepare(config(), pat, set->fonts[i]);
      if (!full) continue;
      // macOS's LastResort claims every character, and draws each as a box.
      if (names_match(full, FC_FAMILY, ".LastResort") || names_match(full, FC_FAMILY, "LastResort")) {
        if (!last_resort) last_resort = from_pattern(full, bold, italic);
      } else {
        found = from_pattern(full, bold, italic);
      }
      FcPatternDestroy(full);
    }
    FcFontSetDestroy(set);
  }
  if (!found) found = last_resort;
  FcCharSetDestroy(want);
  FcPatternDestroy(pat);
  cache[key] = found;
  return found;
}

std::shared_ptr<Sized> open(const FontRef& f, float px) {
  static std::map<std::pair<FontRef, long>, std::shared_ptr<Sized>> cache;
  if (f.path.empty() || !(px > 0)) return nullptr;
  const auto key = std::make_pair(f, std::lround(px * 64));
  if (auto it = cache.find(key); it != cache.end()) return it->second;
  if (cache.size() > 256) cache.clear();  // a zoom through many sizes; open ones stay alive where used

  auto s = std::make_shared<Sized>();
  s->ref = f;
  s->px = px;
  if (FT_New_Face(library(), f.path.c_str(), f.index, &s->face) != 0) return cache[key] = nullptr;
  if (FT_IS_SCALABLE(s->face)) {
    FT_Set_Char_Size(s->face, 0, static_cast<FT_F26Dot6>(std::lround(px * 64)), 72, 72);
    s->load_flags = FT_LOAD_COLOR | FT_LOAD_TARGET_LIGHT;
  } else if (s->face->num_fixed_sizes > 0) {
    // Pictures in fixed sizes (colour emoji): the smallest at least this size, then scaled down.
    int best = 0;
    for (int i = 0; i < s->face->num_fixed_sizes; ++i) {
      const float ppem = s->face->available_sizes[i].y_ppem / 64.f, have = s->face->available_sizes[best].y_ppem / 64.f;
      if ((ppem >= px && (have < px || ppem < have)) || (have < px && ppem > have)) best = i;
    }
    FT_Select_Size(s->face, best);
    s->scale = px / (s->face->available_sizes[best].y_ppem / 64.f);
  }
  if (f.slant) {
    FT_Matrix shear{0x10000, static_cast<FT_Fixed>(0.2 * 0x10000), 0, 0x10000};
    FT_Set_Transform(s->face, &shear, nullptr);
  }
  s->hb = hb_ft_font_create_referenced(s->face);
  hb_ft_font_set_load_flags(s->hb, s->load_flags);
  return cache[key] = s;
}

bool joins_previous(char32_t c, char32_t prev) {
  if (prev == 0x200D) return true;                                  // after a zero-width joiner
  if (c == 0x200D || (c >= 0xFE00 && c <= 0xFE0F)) return true;     // joiner, variation selectors
  if (c >= 0x1F3FB && c <= 0x1F3FF) return true;                    // skin tones
  if (c >= 0xE0020 && c <= 0xE007F) return true;                    // flag tags
  if (c >= 0x1F1E6 && c <= 0x1F1FF && prev >= 0x1F1E6 && prev <= 0x1F1FF) return true;  // flag pairs
  const auto cat = hb_unicode_general_category(hb_unicode_funcs_get_default(), c);
  return cat == HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK || cat == HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK ||
         cat == HB_UNICODE_GENERAL_CATEGORY_ENCLOSING_MARK;
}

// A glyph's picture, as coverage or premultiplied RGBA, placed with its top left at (x, y).
struct Piece {
  int x = 0, y = 0, w = 0, h = 0;
  bool color = false;
  std::vector<uint8_t> px;  // 1 or 4 bytes a pixel
};

// Shrinks or grows a picture by averaging the source pixels each target pixel covers.
void resample(Piece& p, float scale) {
  const int w = std::max(1, static_cast<int>(std::lround(p.w * scale))), h = std::max(1, static_cast<int>(std::lround(p.h * scale)));
  const int n = p.color ? 4 : 1;
  std::vector<uint8_t> out(static_cast<size_t>(w) * h * n);
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x) {
      const int sx0 = x * p.w / w, sx1 = std::max(sx0 + 1, (x + 1) * p.w / w);
      const int sy0 = y * p.h / h, sy1 = std::max(sy0 + 1, (y + 1) * p.h / h);
      for (int k = 0; k < n; ++k) {
        int sum = 0;
        for (int sy = sy0; sy < sy1; ++sy)
          for (int sx = sx0; sx < sx1; ++sx) sum += p.px[(static_cast<size_t>(sy) * p.w + sx) * n + k];
        out[(static_cast<size_t>(y) * w + x) * n + k] = static_cast<uint8_t>(sum / ((sx1 - sx0) * (sy1 - sy0)));
      }
    }
  p.w = w, p.h = h, p.px = std::move(out);
}

std::optional<Piece> render(const Placed& g, float origin_x, int baseline) {
  const Sized& s = *g.font;
  if (FT_Load_Glyph(s.face, g.glyph, s.load_flags) != 0) return std::nullopt;
  FT_GlyphSlot slot = s.face->glyph;
  if (s.ref.embolden && slot->format == FT_GLYPH_FORMAT_OUTLINE) FT_GlyphSlot_Embolden(slot);
  if (slot->format != FT_GLYPH_FORMAT_BITMAP && FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL) != 0) return std::nullopt;
  const FT_Bitmap& b = slot->bitmap;
  Piece p;
  p.w = static_cast<int>(b.width), p.h = static_cast<int>(b.rows);
  if (p.w <= 0 || p.h <= 0) return std::nullopt;
  p.color = b.pixel_mode == FT_PIXEL_MODE_BGRA;
  p.px.resize(static_cast<size_t>(p.w) * p.h * (p.color ? 4 : 1));
  for (int y = 0; y < p.h; ++y) {
    const uint8_t* row = b.buffer + static_cast<ptrdiff_t>(y) * b.pitch;
    for (int x = 0; x < p.w; ++x) {
      const size_t at = static_cast<size_t>(y) * p.w + x;
      if (b.pixel_mode == FT_PIXEL_MODE_BGRA) {  // already premultiplied
        p.px[at * 4 + 0] = row[x * 4 + 2];
        p.px[at * 4 + 1] = row[x * 4 + 1];
        p.px[at * 4 + 2] = row[x * 4 + 0];
        p.px[at * 4 + 3] = row[x * 4 + 3];
      } else if (b.pixel_mode == FT_PIXEL_MODE_MONO) {
        p.px[at] = (row[x / 8] >> (7 - x % 8)) & 1 ? 255 : 0;
      } else {
        p.px[at] = row[x];
      }
    }
  }
  float left = static_cast<float>(slot->bitmap_left), top = static_cast<float>(slot->bitmap_top);
  if (s.scale != 1) {
    resample(p, s.scale);
    left *= s.scale, top *= s.scale;
  }
  p.x = static_cast<int>(std::lround(origin_x + g.x + left));
  p.y = static_cast<int>(std::lround(baseline - g.y - top));
  return p;
}

}  // namespace

std::optional<FontRef> find(const std::string& family, bool bold, bool italic, bool mono, bool exact) {
  std::lock_guard lock(g_mu);
  if (exact && family.empty()) return std::nullopt;
  const std::string name = family.empty() ? (mono ? "monospace" : "serif") : family;
  FcPattern* pat = FcPatternCreate();
  FcPatternAddString(pat, FC_FAMILY, reinterpret_cast<const FcChar8*>(name.c_str()));
  add_style(pat, bold, italic);
  FcConfigSubstitute(config(), pat, FcMatchPattern);
  FcDefaultSubstitute(pat);
  FcResult r;
  FcPattern* match = FcFontMatch(config(), pat, &r);
  FcPatternDestroy(pat);
  if (!match) return std::nullopt;
  std::optional<FontRef> f;
  // Fontconfig always finds something: check it's the font asked for.
  if (!exact || names_match(match, FC_FAMILY, family) || names_match(match, FC_FULLNAME, family) ||
      names_match(match, FC_POSTSCRIPT_NAME, family))
    f = from_pattern(match, bold, italic);
  FcPatternDestroy(match);
  return f;
}

Metrics metrics(const FontRef& font, float px) {
  std::lock_guard lock(g_mu);
  Metrics m{px * 0.8f, px * 0.2f, px * 0.7f, px * 0.5f};
  auto s = open(font, px);
  if (!s) return m;
  const FT_Size_Metrics& sm = s->face->size->metrics;
  m.ascent = sm.ascender / 64.f * s->scale;
  m.descent = -sm.descender / 64.f * s->scale;
  auto height_of = [&](char32_t c, float fallback) {
    if (FT_Load_Char(s->face, c, FT_LOAD_NO_BITMAP | FT_LOAD_NO_HINTING) != 0) return fallback;
    return s->face->glyph->metrics.horiBearingY / 64.f * s->scale;
  };
  const auto* os2 = static_cast<const TT_OS2*>(FT_Get_Sfnt_Table(s->face, FT_SFNT_OS2));
  const float em = s->face->units_per_EM ? static_cast<float>(s->face->units_per_EM) : 0;
  if (os2 && os2->version >= 2 && os2->sCapHeight > 0 && em > 0) {
    m.cap_height = os2->sCapHeight * px / em;
    m.x_height = os2->sxHeight * px / em;
  } else {
    m.cap_height = height_of('H', m.cap_height);
    m.x_height = height_of('x', m.x_height);
  }
  return m;
}

std::string full_name(const FontRef& font) {
  std::lock_guard lock(g_mu);
  auto s = open(font, 16);
  if (!s) return "";
  std::string name = s->face->family_name ? s->face->family_name : "";
  const std::string style = s->face->style_name ? s->face->style_name : "";
  if (!style.empty() && style != "Regular" && style != "Book") name += " " + style;
  if (font.embolden) name += " (bold)";
  if (font.slant) name += " (slanted)";
  return name;
}

Run shape(std::string_view text, const FontRef& font, float px, bool bold, bool italic) {
  std::lock_guard lock(g_mu);
  Run run;
  auto primary = open(font, px);
  if (!primary || text.empty()) return run;

  // Split the text where the font changes: each character in the font asked for if it has it,
  // or else in one that does. Marks and joiners stay with what they belong to.
  struct Item {
    size_t start, end;
    std::shared_ptr<Sized> font;
  };
  std::vector<Item> items;
  char32_t prev = 0;
  for (size_t i = 0; i < text.size();) {
    const size_t start = i;
    const char32_t c = decode(text, i);
    std::shared_ptr<Sized> f;
    if (!items.empty() && joins_previous(c, prev)) {
      items.back().end = i;
      prev = c;
      continue;
    }
    if (c < 0x20 || FT_Get_Char_Index(primary->face, c) != 0) f = primary;
    else if (auto other = covering(c, bold, italic)) f = open(*other, px);
    if (!f) f = primary;  // nothing has it: the font's own "missing" box
    if (!items.empty() && items.back().font == f) items.back().end = i;
    else items.push_back({start, i, f});
    prev = c;
  }

  float pen = 0;
  hb_buffer_t* buf = hb_buffer_create();
  for (const Item& item : items) {
    hb_buffer_clear_contents(buf);
    // The whole text goes in, so shaping sees the context around the item.
    hb_buffer_add_utf8(buf, text.data(), static_cast<int>(text.size()), static_cast<unsigned>(item.start),
                       static_cast<int>(item.end - item.start));
    hb_buffer_guess_segment_properties(buf);
    hb_shape(item.font->hb, buf, nullptr, 0);
    unsigned n = 0;
    const hb_glyph_info_t* info = hb_buffer_get_glyph_infos(buf, &n);
    const hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buf, &n);
    const float k = item.font->scale / 64.f;
    for (unsigned g = 0; g < n; ++g) {
      run.glyphs.push_back({item.font, info[g].codepoint, pen + pos[g].x_offset * k, pos[g].y_offset * k});
      pen += pos[g].x_advance * k;
    }
  }
  hb_buffer_destroy(buf);
  run.advance = pen;
  return run;
}

Glyph rasterize(const Run& run, int w, int h, float x, int baseline) {
  std::lock_guard lock(g_mu);
  Glyph out;
  out.w = std::max(0, w), out.h = std::max(0, h);
  std::vector<Piece> pieces;
  for (const Placed& g : run.glyphs)
    if (auto p = render(g, x, baseline)) {
      out.color = out.color || p->color;
      pieces.push_back(std::move(*p));
    }
  const int n = out.color ? 4 : 1;
  out.data.assign(static_cast<size_t>(out.w) * out.h * n, 0);
  for (const Piece& p : pieces)
    for (int y = std::max(0, -p.y); y < p.h && p.y + y < out.h; ++y)
      for (int px = std::max(0, -p.x); px < p.w && p.x + px < out.w; ++px) {
        uint8_t* d = out.data.data() + (static_cast<size_t>(p.y + y) * out.w + p.x + px) * n;
        const size_t at = static_cast<size_t>(y) * p.w + px;
        // Over: what's drawn goes on top of what's there. Plain text, in colour pictures, is white.
        uint8_t s[4];
        if (p.color) std::memcpy(s, &p.px[at * 4], 4);
        else s[0] = s[1] = s[2] = s[3] = p.px[at];
        if (!s[3]) continue;
        for (int k = 0; k < n; ++k) {
          const int src = n == 4 ? s[k] : s[3];
          d[k] = static_cast<uint8_t>(std::min(255, src + d[k] * (255 - s[3]) / 255));
        }
      }
  return out;
}

}  // namespace axtui::ft
