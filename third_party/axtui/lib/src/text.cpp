#include "axtui/text.hpp"

#include <cstdio>

namespace axtui {

char32_t decode(std::string_view s, size_t& i) {
  auto byte = [&](size_t k) { return static_cast<unsigned char>(s[k]); };
  unsigned char b = byte(i);
  if (b < 0x80) return ++i, b;
  int n = b >= 0xF0 && b < 0xF5 ? 3 : b >= 0xE0 && b < 0xF0 ? 2 : b >= 0xC2 && b < 0xE0 ? 1 : 0;
  if (!n || i + static_cast<size_t>(n) >= s.size()) return ++i, 0xFFFD;
  char32_t c = b & (0x3F >> n);
  for (int k = 1; k <= n; ++k) {
    if ((byte(i + k) & 0xC0) != 0x80) return ++i, 0xFFFD;
    c = (c << 6) | (byte(i + k) & 0x3F);
  }
  const char32_t least[] = {0, 0x80, 0x800, 0x10000};
  if (c < least[n] || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) return ++i, 0xFFFD;
  i += n + 1;
  return c;
}

void append_utf8(std::string& o, char32_t c) {
  auto put = [&](char32_t x) { o.push_back(static_cast<char>(x)); };
  if (c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) c = 0xFFFD;
  if (c < 0x80) put(c);
  else if (c < 0x800) put(0xC0 | c >> 6), put(0x80 | (c & 63));
  else if (c < 0x10000) put(0xE0 | c >> 12), put(0x80 | (c >> 6 & 63)), put(0x80 | (c & 63));
  else put(0xF0 | c >> 18), put(0x80 | (c >> 12 & 63)), put(0x80 | (c >> 6 & 63)), put(0x80 | (c & 63));
}

static bool combining(char32_t c) {
  return (c >= 0x300 && c <= 0x36F) || (c >= 0x483 && c <= 0x489) || (c >= 0x591 && c <= 0x5BD) ||
         (c >= 0x610 && c <= 0x61A) || (c >= 0x64B && c <= 0x65F) || (c >= 0x93A && c <= 0x94D && c != 0x93D) ||
         (c >= 0xE31 && c <= 0xE3A && c != 0xE32 && c != 0xE33) || (c >= 0xE47 && c <= 0xE4E) ||
         (c >= 0x1AB0 && c <= 0x1AFF) || (c >= 0x1DC0 && c <= 0x1DFF) || (c >= 0x20D0 && c <= 0x20FF) ||
         (c >= 0xFE20 && c <= 0xFE2F) || c == 0xFE0E || c == 0xFE0F || (c >= 0x1F3FB && c <= 0x1F3FF);
}

static bool pictograph(char32_t c) { return (c >= 0x2190 && c <= 0x2BFF) || (c >= 0x1F000 && c <= 0x1FAFF); }
static bool flag_letter(char32_t c) { return c >= 0x1F1E6 && c <= 0x1F1FF; }

int char_width(char32_t c) {
  if (c < 0x300) return 1;
  if (combining(c) && !(c >= 0x1F3FB && c <= 0x1F3FF)) return 0;
  if ((c >= 0x1100 && c <= 0x115F) || (c >= 0x2E80 && c <= 0x303E) || (c >= 0x3041 && c <= 0x33FF) ||
      (c >= 0x3400 && c <= 0x4DBF) || (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0xA000 && c <= 0xA4CF) ||
      (c >= 0xAC00 && c <= 0xD7A3) || (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFE30 && c <= 0xFE6F) ||
      (c >= 0xFF00 && c <= 0xFF60) || (c >= 0xFFE0 && c <= 0xFFE6) || (c >= 0x1F300 && c <= 0x1FAFF) ||
      flag_letter(c) || (c >= 0x20000 && c <= 0x3FFFD))
    return 2;
  return 1;
}

Cluster next_cluster(std::string_view s, size_t& i) {
  size_t start = i;
  char32_t base = decode(s, i);
  int cols = char_width(base);
  if (cols == 0) cols = 1;
  bool joined_flag = false;
  while (i < s.size() && base >= 0x20) {
    size_t j = i;
    char32_t c = decode(s, j);
    if (flag_letter(base) && flag_letter(c) && !joined_flag) {
      joined_flag = true;
      i = j;
    } else if (combining(c)) {
      if (c == 0xFE0F && pictograph(base)) cols = 2;
      i = j;
    } else if (c == 0x200D && pictograph(base) && j < s.size()) {
      size_t k = j;
      if (!pictograph(decode(s, k))) break;
      i = k;
    } else {
      break;
    }
    if (i - start > 64) break;  // a pile of accents isn't one character
  }
  return {s.substr(start, i - start), cols};
}

int text_cols(std::string_view s) {
  int n = 0;
  for (size_t i = 0; i < s.size();) n += next_cluster(s, i).cols;
  return n;
}

std::string visible(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  char32_t before = 0;
  for (size_t i = 0; i < s.size();) {
    char32_t c = decode(s, i);
    bool join = false;
    if (c == 0x200D && (pictograph(before) || combining(before)) && i < s.size()) {
      size_t k = i;
      join = pictograph(decode(s, k));
    }
    before = c;
    bool hidden = (c < 0x20 && c != '\n' && c != '\t') || (c >= 0x7F && c < 0xA0) || c == 0xAD || c == 0x34F ||
                  c == 0x61C || c == 0x115F || c == 0x1160 || c == 0x3164 || c == 0xFFA0 || (c >= 0x180B && c <= 0x180F) ||
                  (c >= 0x200B && c <= 0x200F) || (c >= 0x2028 && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) ||
                  (c >= 0xFE00 && c <= 0xFE0D) || c == 0xFEFF || (c >= 0xFFF0 && c <= 0xFFFB) ||
                  (c >= 0xE0000 && c <= 0xE0FFF);
    if (c == '\t') out += "    ";
    else if (hidden && !join) {
      char b[16];
      std::snprintf(b, sizeof b, "<U+%04X>", static_cast<unsigned>(c));
      out += b;
    } else append_utf8(out, c);
  }
  return out;
}

std::string base64(std::string_view s) {
  static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string o;
  o.reserve((s.size() + 2) / 3 * 4);
  for (size_t i = 0; i < s.size(); i += 3) {
    uint32_t v = static_cast<unsigned char>(s[i]) << 16;
    if (i + 1 < s.size()) v |= static_cast<unsigned char>(s[i + 1]) << 8;
    if (i + 2 < s.size()) v |= static_cast<unsigned char>(s[i + 2]);
    o += t[v >> 18];
    o += t[v >> 12 & 63];
    o += i + 1 < s.size() ? t[v >> 6 & 63] : '=';
    o += i + 2 < s.size() ? t[v & 63] : '=';
  }
  return o;
}

}  // namespace axtui
