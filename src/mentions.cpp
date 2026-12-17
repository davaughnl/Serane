#include "mentions.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <tuple>

namespace fs = std::filesystem;

namespace ax {

namespace {
constexpr size_t kMaxFile = 100 * 1024;   // of one file's text
constexpr size_t kMaxTotal = 400 * 1024;  // of all of them
constexpr size_t kMaxListed = 200;        // entries of a folder

bool space(char c) { return std::isspace(static_cast<unsigned char>(c)); }

std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string resolve(const std::string& rel, const std::string& cwd) {
  if (rel.rfind("~/", 0) == 0)
    if (const char* home = std::getenv("HOME")) return (fs::path(home) / rel.substr(2)).lexically_normal().string();
  fs::path p(rel);
  return (p.is_absolute() ? p : fs::path(cwd) / p).lexically_normal().string();
}

bool exists(const std::string& path, bool& dir) {
  std::error_code ec;
  const fs::file_status st = fs::status(path, ec);
  if (ec) return false;
  dir = fs::is_directory(st);
  return dir || fs::is_regular_file(st);
}

std::string read_start(const std::string& path, size_t max, bool& cut) {
  std::ifstream in(path, std::ios::binary);
  std::string out(max + 1, '\0');
  in.read(out.data(), static_cast<std::streamsize>(out.size()));
  out.resize(static_cast<size_t>(in.gcount()));
  cut = out.size() > max;
  if (cut) {
    out.resize(max);
    while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80) out.pop_back();  // whole characters
    if (!out.empty() && static_cast<unsigned char>(out.back()) >= 0xC0) out.pop_back();
  }
  return out;
}

std::string listing(const std::string& path) {
  std::vector<std::string> names;
  std::error_code ec;
  for (fs::directory_iterator it(path, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
       it.increment(ec)) {
    std::string name = it->path().filename().string();
    if (name == ".git" || name == ".DS_Store") continue;
    std::error_code ec2;
    names.push_back(name + (it->is_directory(ec2) ? "/" : ""));
  }
  std::sort(names.begin(), names.end());
  std::string out;
  for (size_t i = 0; i < names.size() && i < kMaxListed; ++i) out += names[i] + "\n";
  if (names.size() > kMaxListed) out += "… and " + std::to_string(names.size() - kMaxListed) + " more\n";
  return out.empty() ? "(empty)\n" : out;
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
      size_t end = i + 1;
      while (end < text.size() && !space(text[end])) ++end;
      rel = text.substr(i + 1, end - i - 1);
      i = end - 1;
    }
    // Punctuation after a path, as in "look at @a.cpp, then", isn't part of it unless the file says so.
    bool dir = false;
    std::string path;
    while (!rel.empty()) {
      path = resolve(rel, cwd);
      if (exists(path, dir)) break;
      if (!std::strchr(".,;:!?)]}'\"`", rel.back())) {
        rel.clear();
        break;
      }
      rel.pop_back();
    }
    if (rel.empty() || !seen.insert(path).second) continue;
    out.push_back({rel, path, dir});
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
    if (m.dir) {
      out += "--- folder " + m.rel + " ---\n" + listing(m.path) + "--- end of " + m.rel + " ---\n";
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
    out += "--- end of " + m.rel + " ---\n";
  }
  return out;
}

Partial partial_mention(const std::string& text, size_t cursor) {
  Partial p;
  cursor = std::min(cursor, text.size());
  size_t start = cursor;
  while (start > 0 && !space(text[start - 1])) --start;
  if (start >= text.size() || text[start] != '@') return p;
  p.at = start;
  p.query = text.substr(start + 1, cursor - start - 1);
  if (!p.query.empty() && p.query[0] == '"') p.query.erase(0, 1);
  p.end = cursor;
  while (p.end < text.size() && !space(text[p.end])) ++p.end;
  return p;
}

std::string mention_text(const std::string& path) {
  for (char c : path)
    if (space(c)) return "@\"" + path + "\"";
  return "@" + path;
}

std::vector<std::string> rank_paths(const std::vector<std::string>& paths, const std::string& query, size_t max) {
  std::set<std::string> all(paths.begin(), paths.end());
  for (const std::string& p : paths)
    for (size_t slash = p.find('/'); slash != std::string::npos; slash = p.find('/', slash + 1)) all.insert(p.substr(0, slash + 1));
  // What's typed up to its last / is a folder the path must be in; after it, what its name should match.
  const std::string q = lower(query);
  const size_t cut = q.rfind('/');
  const std::string in = cut == std::string::npos ? "" : q.substr(0, cut + 1);
  const std::string named = cut == std::string::npos ? q : q.substr(cut + 1);
  using Scored = std::tuple<int, size_t, std::string>;  // how well, how long, the path
  std::vector<Scored> found;
  for (const std::string& p : all) {
    const std::string lp = lower(p);
    if (lp.back() == '/' && lp == q) continue;  // the folder already chosen: offer what's in it
    if (!in.empty() && lp.find(in) == std::string::npos) continue;
    const std::string bare = lp.back() == '/' ? lp.substr(0, lp.size() - 1) : lp;
    const std::string name = bare.substr(bare.rfind('/') == std::string::npos ? 0 : bare.rfind('/') + 1);
    int score;
    if (named.empty()) score = static_cast<int>(std::count(bare.begin(), bare.end(), '/'));  // nearest first
    else if (name.rfind(named, 0) == 0) score = 0;
    else if (name.find(named) != std::string::npos) score = 1;
    else if (lp.find(q) != std::string::npos) score = 2;
    else {
      size_t at = 0;
      for (char c : lp)
        if (at < q.size() && c == q[at]) ++at;
      if (at < q.size()) continue;
      score = 3;
    }
    found.emplace_back(score, p.size(), p);
  }
  const size_t n = std::min(max, found.size());
  std::partial_sort(found.begin(), found.begin() + static_cast<long>(n), found.end());
  std::vector<std::string> out;
  for (size_t i = 0; i < n; ++i) out.push_back(std::get<2>(found[i]));
  return out;
}

}  // namespace ax
