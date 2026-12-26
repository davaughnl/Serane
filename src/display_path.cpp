// Replaces the home folder with "~" wherever it stands as whole path components.
#include "display_path.hpp"

#include <cctype>
#include <string>

#include "util.hpp"

namespace ax {
namespace {

// Whether `c` could continue a file name, so /Users/ann is not taken from /Users/anna.
bool name_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.'; }

// Whether `text` from `at` for `size` is whole path components: not inside another path, such as
// /private/Users/ann, and the last name doesn't go on, though a full stop ending a sentence may follow it.
bool whole_components(std::string_view text, size_t at, size_t size) {
  const auto continues = [&](size_t i) { return i < text.size() && name_char(text[i]); };
  if (at > 0 && continues(at - 1)) return false;
  const size_t end = at + size;
  return !continues(end) || (text[end] == '.' && !continues(end + 1));
}

}  // namespace

std::string tilde_home(std::string_view text, std::string_view home) {
  while (home.size() > 1 && home.ends_with('/')) home.remove_suffix(1);
  if (home.size() <= 1) return std::string(text);
  std::string out;
  size_t copied = 0;
  for (size_t at = text.find(home); at != std::string_view::npos; at = text.find(home, at)) {
    if (!whole_components(text, at, home.size())) {
      ++at;
      continue;
    }
    out.append(text, copied, at - copied).push_back('~');
    at += home.size();
    copied = at;
  }
  return out.append(text.substr(copied));
}

std::string tilde_home(std::string_view text) {
  static const std::string home = env_value("HOME");
  return tilde_home(text, home);
}

}  // namespace ax
