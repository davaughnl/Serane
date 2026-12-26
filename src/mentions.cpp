#include "mentions.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <string_view>
#include <tuple>

#include "util.hpp"

namespace fs = std::filesystem;

namespace ax {

namespace {
constexpr size_t kMaxFile = 100 * 1024;   // of one file's text
constexpr size_t kMaxTotal = 400 * 1024;  // of all of them
constexpr size_t kMaxListed = 200;        // entries of a folder

bool space(char c) { return std::isspace(static_cast<unsigned char>(c)); }

size_t word_end(const std::string& text, size_t at) {
  while (at < text.size() && !space(text[at])) ++at;
  return at;
}

std::string resolve(const std::string& rel, const std::string& cwd) {
  if (rel.rfind("~/", 0) == 0)
    if (const char* home = std::getenv("HOME")) return (fs::path(home) / rel.substr(2)).lexically_normal().string();
  return (fs::path(cwd) / rel).lexically_normal().string();  // an absolute rel replaces cwd
}

// ---- Finding them ----

// What an @ at text[at] names, and where its last character is. False for a quote that isn't closed.
bool named_at(const std::string& text, size_t at, std::string& rel, size_t& last) {
  if (text.compare(at + 1, 1, "\"") == 0) {
    last = text.find('"', at + 2);
    if (last == std::string::npos) return false;
    rel = text.substr(at + 2, last - at - 2);
  } else {
    const size_t end = word_end(text, at + 1);
    rel = text.substr(at + 1, end - at - 1);
    last = end - 1;
  }
  return true;
}

bool may_start_after(char c) { return space(c) || std::strchr("([{\"'`", c); }

// The file or folder that `rel` names. Punctuation after a path, as in "look at @a.cpp, then", isn't part of it
// unless the file says so.
std::optional<Mention> existing(std::string rel, const std::string& cwd) {
  while (!rel.empty()) {
    const std::string path = resolve(rel, cwd);
    std::error_code ec;
    const fs::file_status status = fs::status(path, ec);
    const bool dir = !ec && fs::is_directory(status);
    if (dir || (!ec && fs::is_regular_file(status))) return Mention{rel, path, dir};
    if (!std::strchr(".,;:!?)]}'\"`", rel.back())) break;
    rel.pop_back();
  }
  return std::nullopt;
}

// ---- Describing them ----

// Takes a cut piece of UTF-8 back to whole characters.
void drop_partial_character(std::string& s) {
  const auto last = [&] { return static_cast<unsigned char>(s.back()); };
  while (!s.empty() && (last() & 0xC0) == 0x80) s.pop_back();
  if (!s.empty() && last() >= 0xC0) s.pop_back();
}

std::string read_start(const std::string& path, size_t max, bool& cut) {
  std::ifstream in(path, std::ios::binary);
  std::string out(max + 1, '\0');
  in.read(out.data(), static_cast<std::streamsize>(out.size()));
  out.resize(static_cast<size_t>(in.gcount()));
  cut = out.size() > max;
  if (cut) {
    out.resize(max);
    drop_partial_character(out);
  }
  return out;
}

std::vector<std::string> entries(const std::string& path) {
  std::vector<std::string> names;
  std::error_code ec;
  for (fs::directory_iterator it(path, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
    const std::string name = it->path().filename().string();
    if (name == ".git" || name == ".DS_Store") continue;
    std::error_code type;
    names.push_back(name + (it->is_directory(type) ? "/" : ""));
  }
  std::sort(names.begin(), names.end());
  return names;
}

std::string listing(const std::string& path) {
  const std::vector<std::string> names = entries(path);
  if (names.empty()) return "(empty)\n";
  const size_t shown = std::min(names.size(), kMaxListed);
  std::string out;
  for (size_t i = 0; i < shown; ++i) out += names[i] + "\n";
  if (shown < names.size()) out += "… and " + std::to_string(names.size() - shown) + " more\n";
  return out;
}

std::string folder_section(const Mention& m) {
  return "--- folder " + m.rel + " ---\n" + listing(m.path) + "--- end of " + m.rel + " ---\n";
}

// A file's part of the message. `room` is what is left for the text of all files.
std::string file_section(const Mention& m, size_t& room) {
  if (room == 0) return "--- " + m.rel + ": not included, the files before it were long enough; read it if you need it ---\n";
  bool cut = false;
  const std::string text = read_start(m.path, std::min(kMaxFile, room), cut);
  if (text.find('\0') != std::string::npos) return "--- " + m.rel + ": not text, so not included ---\n";
  room -= text.size();
  std::string out = "--- " + m.rel + " ---\n" + text;
  if (!text.empty() && text.back() != '\n') out += "\n";
  if (cut) out += "[cut short here: read the rest of it if you need it]\n";
  return out + "--- end of " + m.rel + " ---\n";
}

// ---- Offering paths ----

// Whether the characters of `query` appear in `path` in that order.
bool in_order(const std::string& query, const std::string& path) {
  size_t found = 0;
  for (const char c : path)
    if (found < query.size() && c == query[found]) ++found;
  return found == query.size();
}

// What has been typed after the @, in lower case. Up to its last / is a folder the path must be in; after it,
// what its name should match.
struct Typed {
  std::string all, folder, name;

  explicit Typed(const std::string& query) : all(lowered(query)) {
    const size_t cut = all.rfind('/') + 1;  // 0 without one
    folder = all.substr(0, cut);
    name = all.substr(cut);
  }

  // How well a lower-case path matches (lower is better), or nothing.
  std::optional<int> score(const std::string& path) const {
    if (path.back() == '/' && path == all) return std::nullopt;  // the folder already chosen: offer what's in it
    if (path.find(folder) == std::string::npos) return std::nullopt;
    std::string_view bare = path;
    if (bare.ends_with('/')) bare.remove_suffix(1);
    if (name.empty()) return static_cast<int>(std::count(bare.begin(), bare.end(), '/'));  // nearest first
    const std::string_view base = bare.substr(bare.rfind('/') + 1);
    if (base.starts_with(name)) return 0;
    if (base.find(name) != std::string_view::npos) return 1;
    if (path.find(all) != std::string::npos) return 2;
    if (in_order(all, path)) return 3;
    return std::nullopt;
  }
};

// The files, and every folder above one of them (ending in /).
std::set<std::string> with_folders(const std::vector<std::string>& paths) {
  std::set<std::string> all(paths.begin(), paths.end());
  for (const std::string& p : paths)
    for (size_t slash = p.find('/'); slash != std::string::npos; slash = p.find('/', slash + 1)) all.insert(p.substr(0, slash + 1));
  return all;
}

}  // namespace

std::vector<Mention> find_mentions(const std::string& text, const std::string& cwd) {
  std::vector<Mention> out;
  std::set<std::string> seen;
  for (size_t at = text.find('@'); at != std::string::npos; at = text.find('@', at + 1)) {
    if (at > 0 && !may_start_after(text[at - 1])) continue;
    std::string rel;
    size_t last = at;
    if (!named_at(text, at, rel, last)) continue;
    if (auto mention = existing(std::move(rel), cwd); mention && seen.insert(mention->path).second)
      out.push_back(std::move(*mention));
    at = last;
  }
  return out;
}

std::string describe_mentions(const std::vector<Mention>& mentions) {
  if (mentions.empty()) return "";
  std::string out =
      "The user mentioned these with @ in their message. This is what they held when it was sent; read them again "
      "before relying on it later, and before replacing a whole file.\n";
  size_t room = kMaxTotal;
  for (const Mention& m : mentions) out += "\n" + (m.dir ? folder_section(m) : file_section(m, room));
  return out;
}

Partial partial_mention(const std::string& text, size_t cursor) {
  cursor = std::min(cursor, text.size());
  size_t at = cursor;
  while (at > 0 && !space(text[at - 1])) --at;
  if (at >= text.size() || text[at] != '@') return {};
  std::string query = text.substr(at + 1, cursor - at - 1);
  if (!query.empty() && query[0] == '"') query.erase(0, 1);
  return {at, word_end(text, cursor), query};
}

std::string mention_text(const std::string& path) {
  return std::any_of(path.begin(), path.end(), space) ? "@\"" + path + "\"" : "@" + path;
}

std::vector<std::string> rank_paths(const std::vector<std::string>& paths, const std::string& query, size_t max) {
  const Typed typed(query);
  std::vector<std::tuple<int, size_t, std::string>> found;  // how well, how long, the path
  for (const std::string& p : with_folders(paths))
    if (const auto score = typed.score(lowered(p))) found.emplace_back(*score, p.size(), p);
  const size_t n = std::min(max, found.size());
  std::partial_sort(found.begin(), found.begin() + static_cast<long>(n), found.end());
  std::vector<std::string> out;
  for (size_t i = 0; i < n; ++i) out.push_back(std::move(std::get<2>(found[i])));
  return out;
}

}  // namespace ax
