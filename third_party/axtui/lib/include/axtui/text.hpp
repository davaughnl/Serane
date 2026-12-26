// UTF-8, character clusters and column widths.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace axtui {

// Decodes the character at `i` and moves past it. Invalid bytes become U+FFFD.
char32_t decode(std::string_view s, size_t& i);
void append_utf8(std::string& out, char32_t c);

// Columns a character takes: 0, 1 or 2.
int char_width(char32_t c);

struct Cluster {
  std::string_view bytes;
  int cols;
};
// What is drawn, and moved over, as one unit (a letter with its accents, an emoji).
Cluster next_cluster(std::string_view s, size_t& i);
int text_cols(std::string_view s);

// Shows control, invisible and direction-changing characters as <U+XXXX>, so that text
// can't disguise itself. Newlines are kept and tabs become spaces.
std::string visible(std::string_view s);

std::string base64(std::string_view s);

}  // namespace axtui
