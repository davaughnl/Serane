#include "display_path.hpp"

#include <cctype>
#include <cstdlib>

namespace ax {

namespace {
// Whether `c` could continue a file name, so /Users/ann is not taken from /Users/anna.
bool name_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.'; }
}  // namespace

std::string tilde_home(std::string_view text, std::string_view home) {
  while (home.size() > 1 && home.back() == '/') home.remove_suffix(1);
  if (home.size() <= 1) return std::string(text);
  std::string out;
  out.reserve(text.size());
  size_t from = 0;
  for (size_t at = text.find(home); at != std::string_view::npos; at = text.find(home, at + 1)) {
    const size_t end = at + home.size();
    // A name goes on after it, but a full stop ending a sentence doesn't.
    const bool stop = end < text.size() && text[end] == '.' && (end + 1 == text.size() || !name_char(text[end + 1]));
    if (end < text.size() && name_char(text[end]) && !stop) continue;
    if (at > 0 && name_char(text[at - 1])) continue;  // inside another path, such as /private/Users/ann
    out.append(text, from, at - from);
    out += '~';
    from = end;
    at = end - 1;
  }
  out.append(text, from, std::string_view::npos);
  return out;
}

std::string tilde_home(std::string_view text) {
  static const std::string home = [] {
    const char* h = std::getenv("HOME");
    return std::string(h ? h : "");
  }();
  return tilde_home(text, home);
}

}  // namespace ax
