#include "discovery.hpp"
#include "file_io.hpp"
#include "path_policy.hpp"
#include "regex_search.hpp"
#include "workspace.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fnmatch.h>
#include <chrono>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sys/stat.h>

namespace ax {
namespace {
using namespace json;
using View = std::string_view;
constexpr size_t kSearchBytes = 4000, kOutlineBytes = 1800;
ToolResult fail(std::string why) { return {std::move(why), true}; }
View trim(View line) {
  auto first = line.find_first_not_of(" \t\r");
  if (first == View::npos) return {};
  return line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
}
bool ident(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$'; }

// A lexical outline, not a compiler. Keep it linear even for untrusted, generated files.
View declaration(View line) {
  line = trim(line);
  if (line.empty() || line.starts_with("/") || line.starts_with("#") || line.starts_with("*")) return {};
  for (View prefix : {"export ", "default ", "public ", "private ", "protected ", "pub ", "async ", "static "})
    if (line.starts_with(prefix)) line = trim(line.substr(prefix.size()));
  for (View keyword : {"class ", "struct ", "enum ", "interface ", "type ", "trait ", "def ", "fn ", "func ", "function "}) {
    if (!line.starts_with(keyword)) continue;
    View name = trim(line.substr(keyword.size()));
    if (name.starts_with("class ")) name = trim(name.substr(6));
    size_t n = 0;
    while (n < name.size() && ident(name[n])) ++n;
    return name.substr(0, n);
  }
  auto paren = line.find('(');
  if (paren == View::npos || line.ends_with(';')) return {};
  View head = trim(line.substr(0, paren));
  if (head.empty() || head.find_first_of("=.{;}") != View::npos || head.starts_with("return ")) return {};
  size_t first = head.size();
  while (first && (ident(head[first-1]) || head[first-1] == ':' || head[first-1] == '~')) --first;
  View name = head.substr(first);
  for (View control : {"if", "while", "for", "switch", "catch", "return", "sizeof", "else", "match"})
    if (name == control) return {};
  if (!first && name.find("::") == View::npos && !line.ends_with('{')) return {};
  return name;
}

template<class F>
void lines(View data, F visit) {
  long n = 0;
  while (!data.empty()) {
    auto end = data.find('\n');
    if (!visit(++n, data.substr(0, end)) || end == View::npos) return;
    data.remove_prefix(end + 1);
  }
}

bool matches(View name, View query) {
  auto pos = name.rfind("::");
  return name == query || (pos != name.npos && name.substr(pos + 2) == query);
}

// Lexical hints for indented and brace-delimited functions. Never select or rank
// hits by these hints. Discard an uncertain scope instead of attaching it to a peer.
class FunctionScope {
 public:
  void visit(long n, View raw) {
    const auto line = trim(raw);
    if (line.empty() || line.starts_with("//") || line.starts_with('#')) return;
    const size_t indent = raw.find_first_not_of(" \t");
    while (!stack_.empty() && indent <= stack_.back().indent) stack_.pop_back();
    if (!pending_.signature.empty()) {
      if (line == "{" && indent == pending_.indent) stack_.push_back(pending_);
      pending_ = {};
    }
    auto paren = line.find('(');
    if (paren == View::npos || paren > 180) return;
    const auto brace = line.find('{', paren);
    const auto arrow = line.find("=>", paren);
    const bool python = line.starts_with("def ") || line.starts_with("async def ");
    const bool js = arrow != View::npos && brace != View::npos && arrow < brace &&
                    (line.starts_with("const ") || line.starts_with("export const "));
    if (!python && brace != View::npos && line.find('}', brace) != View::npos) return;
    if (!js && declaration(line).empty()) return;
    const View sig = trim(line.substr(0, brace));
    if (python || brace != View::npos) stack_.push_back({indent, n, sig});
    else if (line.find(')', paren) != View::npos && !line.ends_with(';')) pending_ = {indent, n, sig};
  }

  void annotate(long n, Array& row) const {
    if (stack_.empty() || stack_.back().number == n) return;
    const auto& scope = stack_.back();
    row.emplace_back(std::to_string(scope.number) + ": " + clip_text(std::string(scope.signature.substr(0, 164)), 160));
  }

 private:
  struct Entry { size_t indent; long number; View signature; };
  Entry pending_{};
  std::vector<Entry> stack_;
};
}

ToolResult select_symbol(const Value& in, View data, long& offset, long& limit) {
  const auto& query = in["symbol"].as_str();
  bool outline = in["outline"].as_bool();
  if (outline && in.find("symbol")) return fail("Choose either outline or symbol");
  if (!outline && (query.empty() || in.find("offset"))) return fail("Provide a nonempty symbol without offset");
  std::string out;
  long start = 0, end = 0;
  size_t indent = 0;
  bool ambiguous = false;
  lines(data, [&](long n, View line) {
    auto name = declaration(line);
    if (name.empty()) return true;
    size_t depth = line.find_first_not_of(" \t");
    if (outline) {
      if (n < offset) return true;
      auto row = std::to_string(n) + " " + clip_text(std::string(trim(line).substr(0, 200)), 160) + "\n";
      if (out.size() + row.size() > kOutlineBytes) {
        out += "[Continue outline with offset " + std::to_string(n) + "]";
        return false;
      }
      out += row;
    } else {
      if (start && !end && depth <= indent) end = n;
      if (matches(name, query)) {
        if (start) { ambiguous = true; return false; }
        start = n;
        indent = depth;
      }
    }
    return true;
  });
  if (outline) return {out.empty() ? "No declarations recognized. Try a range read." : out};
  if (ambiguous) return fail("Multiple declarations match. Use outline and read a line range.");
  if (!start) return fail("No matching declaration. Try search or a line range.");
  offset = start;
  if (end) limit = std::min(limit, end - start);
  return {};
}

namespace {

// Repeat searches reuse the last snapshot instead of spawning `git ls-files` and lstat-ing every
// file again. The cached file list is trusted only while every guard stamp is unchanged: each
// directory (creating, deleting or renaming anything in it moves its stamp, so new files in
// existing empty folders are caught too), the git index and ignore files (what git lists can
// change without any directory moving). Content edits don't move guards, but search reads file
// contents live and refreshes candidate stamps, so results are never stale. One entry: searches
// in another folder simply replace it.
struct SearchCache {
  std::string cwd;
  std::shared_ptr<const Snapshot> snap;
  std::map<std::string, FileStamp> guards;  // relative path -> lstat stamp; "." is the root
};

FileStamp lstat_stamp(const std::filesystem::path& path) {
  struct stat st {};
  if (lstat(path.c_str(), &st) != 0) return {};
  FileStamp s;
  s.mode = static_cast<uint32_t>(st.st_mode);
#if defined(__APPLE__)
  s.mtime_ns = static_cast<int64_t>(st.st_mtimespec.tv_sec) * 1000000000 + st.st_mtimespec.tv_nsec;
  s.ctime_ns = static_cast<int64_t>(st.st_ctimespec.tv_sec) * 1000000000 + st.st_ctimespec.tv_nsec;
#else
  s.mtime_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
  s.ctime_ns = static_cast<int64_t>(st.st_ctim.tv_sec) * 1000000000 + st.st_ctim.tv_nsec;
#endif
  s.size = static_cast<int64_t>(st.st_size);
  s.inode = static_cast<uint64_t>(st.st_ino);
  s.device = static_cast<uint64_t>(st.st_dev);
  return s;
}

bool heavy_dir(const std::string& name) {
  if (name.empty() || name[0] == '.') return true;
  static const std::set<std::string> heavy = {"node_modules", "target", "dist", "out", "__pycache__",
                                              "venv", "vendor", "Pods", "DerivedData"};
  return heavy.count(name) || name.rfind("build", 0) == 0 || name.rfind("cmake-build-", 0) == 0;
}

// Empty when there is too much to guard cheaply: then searches take a fresh snapshot, as before.
std::map<std::string, FileStamp> guards_for(const std::string& cwd, const Snapshot& snap, int64_t snapshot_start_ns) {
  namespace fs = std::filesystem;
  constexpr size_t kMaxGuards = 20000;
  std::map<std::string, FileStamp> guards;
  auto guard = [&](const std::string& rel) {
    if (!guards.count(rel)) guards.emplace(rel, lstat_stamp(fs::path(cwd) / rel));
  };
  guard(".");
  std::error_code ec;
  fs::recursive_directory_iterator it(cwd, fs::directory_options::skip_permission_denied, ec), end;
  for (; !ec && it != end; it.increment(ec)) {
    if (guards.size() > kMaxGuards) return {};
    const fs::directory_entry& e = *it;
    std::error_code ec2;
    const std::string name = e.path().filename().string();
    if (e.symlink_status(ec2).type() == fs::file_type::directory) {
      if (heavy_dir(name)) { it.disable_recursion_pending(); continue; }
      guard(e.path().lexically_relative(cwd).string());
    } else if (name == ".gitignore") {
      guard(e.path().lexically_relative(cwd).string());
    }
  }
  // Tracked files can live in folders the walk skips (.github/workflows): guard their folders too.
  for (const auto& [path, stamp] : snap.files) {
    (void)stamp;
    if (guards.size() > kMaxGuards) return {};
    for (fs::path dir = fs::path(path).parent_path(); !dir.empty(); dir = dir.parent_path())
      guard(dir.string());
    if (fs::path(path).filename() == ".gitignore") guard(path);
  }
  // What git lists also depends on its index and ignore rules, which move no directory stamp.
  for (const char* meta : {".git", ".git/index", ".git/info/exclude", ".git/config"}) guard(meta);
  // Anything that moved while the snapshot was taken may not be in it: don't cache then.
  for (const auto& [rel, stamp] : guards)
    if (stamp.mtime_ns > snapshot_start_ns) return {};
  std::ifstream dotgit(fs::path(cwd) / ".git");  // a worktree: ".git" is a file naming the real folder
  std::string line;
  if (std::getline(dotgit, line) && line.rfind("gitdir: ", 0) == 0) {
    fs::path gitdir = line.substr(8);
    if (gitdir.is_relative()) gitdir = fs::path(cwd) / gitdir;
    guards.emplace(".git/index", lstat_stamp(gitdir / "index"));
  }
  return guards;
}

Snapshot cached_snapshot(const std::string& cwd, const std::atomic<bool>* cancel) {
  static std::mutex mu;
  static SearchCache cache;
  std::lock_guard<std::mutex> lock(mu);
  if (cache.snap && cache.cwd == cwd) {
    bool fresh = true;
    for (const auto& [rel, stamp] : cache.guards)
      if (lstat_stamp(std::filesystem::path(cwd) / rel) != stamp) { fresh = false; break; }
    if (fresh) return *cache.snap;
  }
  const int64_t start_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
  Snapshot snap = take_snapshot(cwd, cancel);
  cache = {};
  if (snap.ok) {
    std::map<std::string, FileStamp> guards = guards_for(cwd, snap, start_ns);
    if (!guards.empty()) {
      cache.cwd = cwd;
      cache.snap = std::make_shared<const Snapshot>(snap);
      cache.guards = std::move(guards);
    }
  }
  return snap;
}

}  // namespace

ToolResult search_workspace(const Value& in, const ToolContext& ctx) {
  const auto& mode = in["mode"].as_str();
  const bool files = mode == "files", symbols = mode == "symbols", regex = mode == "regex";
  const auto& query = in["query"].as_str();
  const auto& glob = in["glob"].as_str();
  for (const char* key : {"mode", "glob", "query"})
    if (in.find(key) && !in[key].is_string()) return fail(std::string(key) + " must be a string");
  if (!mode.empty() && mode != "text" && !files && !symbols && !regex) return fail("mode must be text, regex, files or symbols");
  if (!symbols && !files && query.empty()) return fail("A nonempty query is required for text or regex search");
  if (glob.size() > 256 || query.size() > 1024) return fail("Narrow the search pattern");
  const size_t offset = static_cast<size_t>(std::clamp(in["offset"].as_num(), 0., 1e9));
  Snapshot snapshot = cached_snapshot(ctx.cwd, ctx.cancel);
  if (!snapshot.ok) return fail(snapshot.problem);
  // The cached list is current (a replaced file moves its folder's guard stamp) and contents are
  // read live. Refresh stamps only where staleness could hide a file: regex hits are checked
  // against the stamp, and a file that shrank under the size cap must not stay skipped.
  for (auto& [path, stamp] : snapshot.files) {
    if (!regex && stamp.size <= (4 << 20)) continue;
    if (!glob.empty() && fnmatch(glob.c_str(), path.c_str(), 0)) continue;
    stamp = lstat_stamp(std::filesystem::path(ctx.cwd) / path);
  }
  Array groups;
  size_t found = regex ? offset : 0, used = 0, scanned = 0, skipped = 0;
  Array changed;  // regex mode: files that changed after ripgrep read them
  bool more = false, bounded = false;
  std::map<std::string, bool> folder_sensitive;  // per folder, not per file
  auto eligible = [&](const auto& path, const auto& stamp) {
    if (!S_ISREG(stamp.mode) || (!glob.empty() && fnmatch(glob.c_str(), path.c_str(), 0))) return false;
    const std::filesystem::path rel(path);
    const std::string parent = rel.parent_path().string();
    auto it = folder_sensitive.find(parent);
    if (it == folder_sensitive.end())
      it = folder_sensitive.emplace(parent, sensitive_folder(std::filesystem::path(ctx.cwd) / parent, ctx.cwd)).first;
    if (it->second || secret_file_name(rel.parent_path().filename().string(), rel.filename().string())) return false;
    if (files) return true;
    if (stamp.size > (4 << 20)) { ++skipped; return false; }
    if ((scanned += stamp.size) > (128 << 20)) { bounded = true; return false; }
    return true;
  };
  RegexHits locations;
  if (regex) {
    std::vector<std::string> paths;
    for (const auto& [path, stamp] : snapshot.files) {
      if (ctx.cancel && ctx.cancel->load()) return fail("Search cancelled");
      if (eligible(path, stamp)) paths.push_back(path);
      if (bounded) break;
    }
    locations = regex_search(ctx, query, paths, offset);
    if (!locations.error.empty()) return fail(locations.error);
  }
  for (const auto& [path, stamp] : snapshot.files) {
    if (ctx.cancel && ctx.cancel->load()) return fail("Search cancelled");
    const auto loc = locations.by_path.find(path);
    if (regex) {
      if (loc == locations.by_path.end()) continue;
    } else if (!eligible(path, stamp)) {
      if (bounded) break;
      continue;
    }
    Array hits;
    auto add = [&](Value row) {
      if (found++ < offset) return true;
      const size_t cost = row.dump().size() + 1 + (!files && hits.empty() ? Value(path).dump().size() + 28 : 0);
      if (used && used + cost > kSearchBytes) { more = true; --found; return false; }
      used += cost;
      hits.push_back(std::move(row));
      return true;
    };
    if (files) {
      if (path.find(query) != std::string::npos && add(path)) groups.push_back(path);
    } else {
      const auto full = std::filesystem::path(ctx.cwd) / path;
      // Ripgrep's line numbers only fit the version it read. Skip a file that has changed since, and count
      // its matches as seen so next_offset still lines up with ripgrep's. Text mode reads the current file.
      auto pass = [&] {
        if (regex) found += loc->second.size();
      };
      if (regex && stamp_of(full.string()) != stamp) {
        pass();
        if (changed.size() < 8) changed.emplace_back(path);
        continue;
      }
      std::string data, error;
      if (!read_all(full, data, error)) { ++skipped; pass(); continue; }
      if (data.find('\0') != data.npos) { pass(); continue; }
      FunctionScope scope;
      lines(data, [&](long n, View line) {
        if ((n & 1023) == 0 && ctx.cancel && ctx.cancel->load()) return false;
        scope.visit(n, line);
        if (regex && !loc->second.contains(n)) return true;
        const View field = symbols ? declaration(line) : line;
        if (symbols && field.empty()) return true;
        const auto pos = regex ? loc->second.at(n) : field.find(query);
        if (pos == View::npos || pos > line.size()) return true;
        const size_t from = !symbols && pos > 60 ? pos - 60 : 0;
        auto snippet = line.substr(from, 240);
        Array row{n, (from ? "…" : "") + std::string(trim(snippet)) +
                     (from + snippet.size() < line.size() ? "…" : "")};
        scope.annotate(n, row);
        return add(Value(std::move(row)));
      });
      if (!hits.empty()) groups.emplace_back(Object{{"path", path}, {"matches", std::move(hits)}});
    }
    if (more) break;
  }
  if (ctx.cancel && ctx.cancel->load()) return fail("Search cancelled");
  Value result(Object{{"results", std::move(groups)}});
  if (more || locations.more) result.set("next_offset", found);
  if (bounded) result.set("partial", "Scan limit reached. Narrow glob.");
  if (skipped) result.set("large_or_unreadable", skipped);
  if (!changed.empty()) result.set("changed_during_search", Value(std::move(changed)));
  return {result.dump()};
}
}
