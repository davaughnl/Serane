// Replaces the home folder with "~" wherever it stands as whole path components.
#include "display_path.hpp"

#include <cctype>

#include "util.hpp"

namespace ax {
namespace {

// Whether `c` could continue a file name, so /Users/ann is not taken from /Users/anna.
bool name_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.'; }

// Whether a path component can end at text[end]. A name may not go on there, though a full stop ending a sentence may.
bool ends_name(std::string_view text, size_t end) {
  if (end >= text.size() || !name_char(text[end])) return true;
  const std::string_view rest = text.substr(end + 1);
  return text[end] == '.' && (rest.empty() || !name_char(rest.front()));
}

// Not so inside another path, such as /private/Users/ann.
bool starts_name(std::string_view text, size_t at) { return at == 0 || !name_char(text[at - 1]); }

// The next place at or after `from` where `home` stands as whole components.
size_t find_home(std::string_view text, std::string_view home, size_t from) {
  size_t at = text.find(home, from);
  while (at != std::string_view::npos && !(ends_name(text, at + home.size()) && starts_name(text, at)))
    at = text.find(home, at + 1);
  return at;
}

}  // namespace

std::string tilde_home(std::string_view text, std::string_view home) {
  while (home.size() > 1 && home.ends_with('/')) home.remove_suffix(1);
  if (home.size() <= 1) return std::string(text);
  std::string out;
  size_t from = 0;
  for (size_t at; (at = find_home(text, home, from)) != std::string_view::npos; from = at + home.size()) {
    out.append(text, from, at - from);
    out += '~';
  }
  out.append(text, from);
  return out;
}

std::string tilde_home(std::string_view text) {
  static const std::string home = env_value("HOME");
  return tilde_home(text, home);
}

}  // namespace ax
