#include "mentions.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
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

std::string read_start(const std::string& path, size_t max, bool& cut) {
  std::ifstream in(path, std::ios::binary);
  std::string out(max + 1, '\0');
  in.read(out.data(), static_cast<std::streamsize>(out.size()));
  out.resize(static_cast<size_t>(in.gcount()));
  cut = out.size() > max;
  if (!cut) return out;
  out.resize(max);  // then back to whole characters
  while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80) out.pop_back();
  if (!out.empty() && static_cast<unsigned char>(out.back()) >= 0xC0) out.pop_back();
  return out;
}

std::string listing(const std::string& path) {
  std::vector<std::string> names;
  std::error_code ec;
  for (fs::directory_iterator it(path, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
    const std::string name = it->path().filename().string();
    if (name == ".git" || name == ".DS_Store") continue;
    std::error_code type;
    names.push_back(name + (it->is_directory(type) ? "/" : ""));
  }
  std::sort(names.begin(), names.end());
  std::string out;
  for (size_t i = 0; i < names.size() && i < kMaxListed; ++i) out += names[i] + "\n";
  if (names.size() > kMaxListed) out += "… and " + std::to_string(names.size() - kMaxListed) + " more\n";
  return out.empty() ? "(empty)\n" : out;
}

// How well a lower-case path matches what was typed (lower is better), or -1.
int score(const std::string& path, const std::string& query, const std::string& named) {
  const std::string bare = path.back() == '/' ? path.substr(0, path.size() - 1) : path;
  if (named.empty()) return static_cast<int>(std::count(bare.begin(), bare.end(), '/'));  // nearest first
  const std::string name = bare.substr(bare.rfind('/') + 1);
  if (name.rfind(named, 0) == 0) return 0;
  if (name.find(named) != std::string::npos) return 1;
  if (path.find(query) != std::string::npos) return 2;
  size_t at = 0;
  for (const char c : path)
    if (at < query.size() && c == query[at]) ++at;
  return at < query.size() ? -1 : 3;
}
}  // namespace

std::vector<Mention> find_mentions(const std::string& text, const std::string& cwd) {
  std::vector<Mention> out;
  std::set<std::string> seen;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '@' || (i > 0 && !space(text[i - 1]) && !std::strchr("([{\"'`", text[i - 1]))) continue;
    std::string rel;
    if (i + 1 < text.size() && text[i + 1] == '"') {
      const size_t close = text.find('"', i + 2);
      if (close == std::string::npos) continue;
      rel = text.substr(i + 2, close - i - 2);
      i = close;
    } else {
      const size_t end = word_end(text, i + 1);
      rel = text.substr(i + 1, end - i - 1);
      i = end - 1;
    }
    // Punctuation after a path, as in "look at @a.cpp, then", isn't part of it unless the file says so.
    for (; !rel.empty(); rel.pop_back()) {
      const std::string path = resolve(rel, cwd);
      std::error_code ec;
      const fs::file_status status = fs::status(path, ec);
      if (!ec && (fs::is_directory(status) || fs::is_regular_file(status))) {
        if (seen.insert(path).second) out.push_back({rel, path, fs::is_directory(status)});
        break;
      }
      if (!std::strchr(".,;:!?)]}'\"`", rel.back())) break;
    }
  }
  return out;
}

std::string describe_mentions(const std::vector<Mention>& mentions) {
  if (mentions.empty()) return "";
  std::string out =
      "The user mentioned these with @ in their message. This is what they held when it was sent; read them again "
      "before relying on it later, and before replacing a whole file.\n";
  size_t room = kMaxTotal;
  for (const Mention& m : mentions) {
    out += "\n";
    const std::string end = "--- end of " + m.rel + " ---\n";
    if (m.dir) {
      out += "--- folder " + m.rel + " ---\n" + listing(m.path) + end;
      continue;
    }
    if (room == 0) {
      out += "--- " + m.rel + ": not included, the files before it were long enough; read it if you need it ---\n";
      continue;
    }
    bool cut = false;
    const std::string text = read_start(m.path, std::min(kMaxFile, room), cut);
    if (text.find('\0') != std::string::npos) {
      out += "--- " + m.rel + ": not text, so not included ---\n";
      continue;
    }
    room -= text.size();
    out += "--- " + m.rel + " ---\n" + text;
    if (!text.empty() && text.back() != '\n') out += "\n";
    if (cut) out += "[cut short here: read the rest of it if you need it]\n";
    out += end;
  }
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
  std::set<std::string> all(paths.begin(), paths.end());
  for (const std::string& p : paths)
    for (size_t slash = p.find('/'); slash != std::string::npos; slash = p.find('/', slash + 1)) all.insert(p.substr(0, slash + 1));
  // What's typed up to its last / is a folder the path must be in; after it, what its name should match.
  const std::string q = lowered(query);
  const size_t cut = q.rfind('/') + 1;  // 0 without one
  const std::string in = q.substr(0, cut), named = q.substr(cut);
  std::vector<std::tuple<int, size_t, std::string>> found;  // how well, how long, the path
  for (const std::string& p : all) {
    const std::string lower = lowered(p);
    if (lower.back() == '/' && lower == q) continue;  // the folder already chosen: offer what's in it
    if (lower.find(in) == std::string::npos) continue;
    if (const int s = score(lower, q, named); s >= 0) found.emplace_back(s, p.size(), p);
  }
  const size_t n = std::min(max, found.size());
  std::partial_sort(found.begin(), found.begin() + static_cast<long>(n), found.end());
  std::vector<std::string> out;
  for (size_t i = 0; i < n; ++i) out.push_back(std::get<2>(found[i]));
  return out;
}

}  // namespace ax
