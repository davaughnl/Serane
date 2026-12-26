#include "axtui/png.hpp"

#include <zlib.h>

#include <cstdio>

namespace axtui {

bool write_png(const Canvas& c, const std::string& path) {
  std::string raw;
  for (int y = 0; y < c.height(); ++y) {
    raw.push_back(0);
    raw.append(reinterpret_cast<const char*>(c.row(y)), static_cast<size_t>(c.width()) * 4);
  }
  uLongf n = compressBound(raw.size());
  std::string packed(n, '\0');
  if (compress2(reinterpret_cast<Bytef*>(packed.data()), &n, reinterpret_cast<const Bytef*>(raw.data()), raw.size(), 6) != Z_OK)
    return false;
  packed.resize(n);
  auto be = [](uint32_t v) {
    return std::string{static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8), static_cast<char>(v)};
  };
  std::string out("\x89PNG\r\n\x1a\n", 8);
  auto chunk = [&](const char* type, const std::string& body) {
    std::string t = type + body;
    out += be(static_cast<uint32_t>(body.size())) + t +
           be(static_cast<uint32_t>(crc32(0, reinterpret_cast<const Bytef*>(t.data()), static_cast<uInt>(t.size()))));
  };
  chunk("IHDR", be(static_cast<uint32_t>(c.width())) + be(static_cast<uint32_t>(c.height())) + std::string("\x08\x06\0\0\0", 5));
  chunk("IDAT", packed);
  chunk("IEND", "");
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  bool ok = std::fwrite(out.data(), 1, out.size(), f) == out.size();
  return std::fclose(f) == 0 && ok;
}

}  // namespace axtui
