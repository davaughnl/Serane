// Text, environment and path helpers shared across the codebase, so they behave the same everywhere.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>

namespace ax {

// ASCII-lowercased copy. Bytes outside ASCII are left as they are.
inline std::string lowered(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

// Without the given characters at either end.
inline std::string_view trimmed_view(std::string_view s, std::string_view space = " \t\r\n") {
  const size_t from = s.find_first_not_of(space);
  return from == std::string_view::npos ? "" : s.substr(from, s.find_last_not_of(space) - from + 1);
}
inline std::string trimmed(std::string_view s, std::string_view space = " \t\r\n") {
  return std::string(trimmed_view(s, space));
}

inline std::string hex_encode(std::string_view data) {
  std::string out;
  for (unsigned char c : data) out += {"0123456789abcdef"[c >> 4], "0123456789abcdef"[c & 15]};
  return out;
}

inline std::string lower_extension(const std::string& path) {
  return lowered(std::filesystem::path(path).extension().string());
}

// Nothing but the given characters.
inline bool blank(std::string_view s, std::string_view space = " \t\r\n") {
  return s.find_first_not_of(space) == std::string_view::npos;
}

// An environment variable's value, or "" when it isn't set.
inline std::string env_value(const char* name) {
  const char* v = std::getenv(name);
  return v ? v : "";
}

// Whether `path` is `dir` or under it, compared by path component.
inline bool path_inside(const std::filesystem::path& path, const std::filesystem::path& dir) {
  return std::mismatch(dir.begin(), dir.end(), path.begin(), path.end()).first == dir.end();
}

// The same for paths held as text, exactly as written: no normalization, so a trailing '/' in `dir` matters.
inline bool text_path_inside(std::string_view path, std::string_view dir) {
  return path.starts_with(dir) && (path.size() == dir.size() || path[dir.size()] == '/');
}

}  // namespace ax
