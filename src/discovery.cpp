#include "discovery.hpp"
#include "file_io.hpp"
#include "path_policy.hpp"
#include "regex_search.hpp"
#include "util.hpp"
#include "workspace.hpp"

#include <fnmatch.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

namespace ax {
namespace {
using namespace json;
using View = std::string_view;
constexpr size_t kSearchBytes = 4000, kOutlineBytes = 1800;
ToolResult fail(std::string why) { return {std::move(why), true}; }
bool ident(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$'; }

View trim(View text) { return trimmed_view(text, " \t\r"); }

View skip_prefix(View line, View prefix) {
  return line.starts_with(prefix) ? trim(line.substr(prefix.size())) : line;
}

// The name after a word that declares one, such as "class" or "def"; nothing if the line starts with no such word.
std::optional<View> keyword_name(View line) {
  for (View keyword : {"class ", "struct ", "enum ", "interface ", "type ", "trait ", "def ", "fn ", "func ", "function "}) {
    if (!line.starts_with(keyword)) continue;
    const View name = skip_prefix(trim(line.substr(keyword.size())), "class ");  // as in "enum class"
    size_t n = 0;
    while (n < name.size() && ident(name[n])) ++n;
    return name.substr(0, n);
  }
  return std::nullopt;
}

// The name of a function in the C family's way, "type name(": the words before the first parenthesis.
View function_name(View line) {
  const auto paren = line.find('(');
  if (paren == View::npos || line.ends_with(';')) return {};
  const View head = trim(line.substr(0, paren));
  if (head.empty() || head.find_first_of("=.{;}") != View::npos || head.starts_with("return ")) return {};
  size_t first = head.size();
  while (first && (ident(head[first-1]) || head[first-1] == ':' || head[first-1] == '~')) --first;
  const View name = head.substr(first);
  for (View control : {"if", "while", "for", "switch", "catch", "return", "sizeof", "else", "match"})
    if (name == control) return {};
  // A bare "name(...)" is a call, unless it is qualified or opens a body.
  if (!first && name.find("::") == View::npos && !line.ends_with('{')) return {};
  return name;
}

// A lexical outline, not a compiler. Keep it linear even for untrusted, generated files.
View declaration(View line) {
  line = trim(line);
  if (line.empty() || line.starts_with("/") || line.starts_with("#") || line.starts_with("*")) return {};
  for (View modifier : {"export ", "default ", "public ", "private ", "protected ", "pub ", "async ", "static "})
    line = skip_prefix(line, modifier);
  if (const auto name = keyword_name(line)) return *name;
  return function_name(line);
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
    const auto line = trimmed_view(raw, " \t\r");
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
    const View sig = trimmed_view(line.substr(0, brace), " \t\r");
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
}  // namespace

namespace {

// The declarations from line `offset` on, as many as fit.
ToolResult outline_of(View data, long offset) {
  std::string out;
  lines(data, [&](long n, View line) {
    if (declaration(line).empty() || n < offset) return true;
    const auto row = std::to_string(n) + " " + clip_text(std::string(trim(line).substr(0, 200)), 160) + "\n";
    if (out.size() + row.size() > kOutlineBytes) {
      out += "[Continue outline with offset " + std::to_string(n) + "]";
      return false;
    }
    out += row;
    return true;
  });
  return {out.empty() ? "No declarations recognized. Try a range read." : out};
}

// Sets offset and limit to the lines of the one declaration of this name: up to the next one indented no further.
ToolResult find_declaration(View data, View query, long& offset, long& limit) {
  long start = 0, end = 0;
  size_t indent = 0;
  bool ambiguous = false;
  lines(data, [&](long n, View line) {
    const View name = declaration(line);
    if (name.empty()) return true;
    const size_t depth = line.find_first_not_of(" \t");
    if (start && !end && depth <= indent) end = n;
    if (!matches(name, query)) return true;
    if (start) {
      ambiguous = true;
      return false;
    }
    start = n;
    indent = depth;
    return true;
  });
  if (ambiguous) return fail("Multiple declarations match. Use outline and read a line range.");
  if (!start) return fail("No matching declaration. Try search or a line range.");
  offset = start;
  if (end) limit = std::min(limit, end - start);
  return {};
}

}  // namespace

ToolResult select_symbol(const Value& in, View data, long& offset, long& limit) {
  const auto& query = in["symbol"].as_str();
  const bool outline = in["outline"].as_bool();
  if (outline && in.find("symbol")) return fail("Choose either outline or symbol");
  if (!outline && (query.empty() || in.find("offset"))) return fail("Provide a nonempty symbol without offset");
  return outline ? outline_of(data, offset) : find_declaration(data, query, offset, limit);
}

namespace {

// Repeat searches reuse the last snapshot instead of running `git ls-files` and lstat-ing every file again.
// The list is trusted only while every guard stamp is unchanged: each directory (creating, deleting or renaming
// in it moves its stamp), the git index and ignore files (they change what git lists without any directory
// moving). Content edits don't move guards, but search reads contents live. One entry is kept.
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
#ifdef __APPLE__
  const timespec &modified = st.st_mtimespec, &changed = st.st_ctimespec;
#else
  const timespec &modified = st.st_mtim, &changed = st.st_ctim;
#endif
  s.mtime_ns = static_cast<int64_t>(modified.tv_sec) * 1000000000 + modified.tv_nsec;
  s.ctime_ns = static_cast<int64_t>(changed.tv_sec) * 1000000000 + changed.tv_nsec;
  s.size = static_cast<int64_t>(st.st_size);
  s.inode = static_cast<uint64_t>(st.st_ino);
  s.device = static_cast<uint64_t>(st.st_dev);
  return s;
}

constexpr size_t kMaxGuards = 20000;
using Guards = std::map<std::string, FileStamp>;

void guard(Guards& guards, const std::string& cwd, const std::string& rel) {
  if (!guards.count(rel)) guards.emplace(rel, lstat_stamp(std::filesystem::path(cwd) / rel));
}

// Every folder of the tree and every ignore file in it. False when there are too many.
bool guard_tree(Guards& guards, const std::string& cwd) {
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::recursive_directory_iterator it(cwd, fs::directory_options::skip_permission_denied, ec), end;
  for (; !ec && it != end; it.increment(ec)) {
    if (guards.size() > kMaxGuards) return false;
    const fs::directory_entry& e = *it;
    std::error_code status_error;
    const std::string name = e.path().filename().string();
    const bool folder = e.symlink_status(status_error).type() == fs::file_type::directory;
    if (folder && skipped_dir(name)) it.disable_recursion_pending();
    else if (folder || name == ".gitignore") guard(guards, cwd, e.path().lexically_relative(cwd).string());
  }
  return true;
}

// Tracked files can live in folders the walk skips (.github/workflows): guard their folders too.
bool guard_listed(Guards& guards, const std::string& cwd, const Snapshot& snap) {
  for (const auto& entry : snap.files) {
    if (guards.size() > kMaxGuards) return false;
    const std::filesystem::path path = entry.first;
    for (auto dir = path.parent_path(); !dir.empty(); dir = dir.parent_path()) guard(guards, cwd, dir.string());
    if (path.filename() == ".gitignore") guard(guards, cwd, entry.first);
  }
  return true;
}

// Anything that moved while the snapshot was taken may not be in it. File stamps come from a clock that can
// trail the real one by a tick, so a change just before the snapshot counts too: a second change within that
// tick would leave the stamp as it was.
bool moved_since(const Guards& guards, int64_t start_ns) {
  constexpr int64_t kClockSlackNs = 50'000'000;
  return std::any_of(guards.begin(), guards.end(), [&](const auto& entry) {
    return entry.second.mtime_ns > start_ns - kClockSlackNs;
  });
}

// In a worktree ".git" is a file naming the real folder, which is where the index is.
void guard_worktree_index(Guards& guards, const std::string& cwd) {
  namespace fs = std::filesystem;
  std::ifstream dotgit(fs::path(cwd) / ".git");
  std::string line;
  if (!std::getline(dotgit, line) || !line.starts_with("gitdir: ")) return;
  fs::path gitdir = line.substr(8);
  if (gitdir.is_relative()) gitdir = fs::path(cwd) / gitdir;
  guards.emplace(".git/index", lstat_stamp(gitdir / "index"));
}

// Empty when there is too much to guard cheaply, or the tree moved: then searches take a fresh snapshot.
Guards guards_for(const std::string& cwd, const Snapshot& snap, int64_t snapshot_start_ns) {
  Guards guards;
  guard(guards, cwd, ".");
  if (!guard_tree(guards, cwd) || !guard_listed(guards, cwd, snap)) return {};
  // What git lists also depends on its index and ignore rules, which move no directory stamp.
  for (const char* meta : {".git", ".git/index", ".git/info/exclude", ".git/config"}) guard(guards, cwd, meta);
  if (moved_since(guards, snapshot_start_ns)) return {};
  guard_worktree_index(guards, cwd);
  return guards;
}

Snapshot cached_snapshot(const std::string& cwd, const std::atomic<bool>* cancel) {
  static std::mutex mu;
  static SearchCache cache;
  std::lock_guard<std::mutex> lock(mu);
  if (cache.snap && cache.cwd == cwd && std::all_of(cache.guards.begin(), cache.guards.end(), [&](const auto& guard) {
        return lstat_stamp(std::filesystem::path(cwd) / guard.first) == guard.second;
      }))
    return *cache.snap;
  const int64_t start_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
  Snapshot snap = take_snapshot(cwd, cancel);
  cache = {};
  if (snap.ok) {
    Guards guards = guards_for(cwd, snap, start_ns);
    if (!guards.empty()) {
      cache.cwd = cwd;
      cache.snap = std::make_shared<const Snapshot>(snap);
      cache.guards = std::move(guards);
    }
  }
  return snap;
}

constexpr off_t kMaxFileBytes = 4 << 20;
constexpr size_t kMaxScanBytes = 128 << 20;

// One search call: which files it looks at, what it found, and how much of that fits in the reply.
class Search {
 public:
  Search(const Value& in, const ToolContext& ctx) : in_(in), ctx_(ctx) {}

  ToolResult run() {
    if (ToolResult refused = read_request(); refused.is_error) return refused;
    Snapshot snapshot = cached_snapshot(ctx_.cwd, ctx_.cancel);
    if (!snapshot.ok) return fail(snapshot.problem);
    restamp(snapshot);
    if (regex_) {
      if (ToolResult refused = run_ripgrep(snapshot); refused.is_error) return refused;
    }
    for (const auto& [path, stamp] : snapshot.files) {
      if (cancelled()) break;
      if (regex_) {
        if (const auto hit = locations_.by_path.find(path); hit != locations_.by_path.end())
          scan_matches(path, stamp, hit->second);
      } else if (!eligible(path, stamp)) {
        if (bounded_) break;
      } else if (files_) {
        list_file(path);
      } else {
        scan_text(path);
      }
      if (more_) break;
    }
    if (cancelled()) return fail("Search cancelled");
    return reply();
  }

 private:
  using Lines = decltype(RegexHits::by_path)::mapped_type;

  ToolResult read_request() {
    const auto& mode = in_["mode"].as_str();
    files_ = mode == "files";
    symbols_ = mode == "symbols";
    regex_ = mode == "regex";
    query_ = in_["query"].as_str();
    glob_ = in_["glob"].as_str();
    for (const char* key : {"mode", "glob", "query"})
      if (in_.find(key) && !in_[key].is_string()) return fail(std::string(key) + " must be a string");
    if (!mode.empty() && mode != "text" && !files_ && !symbols_ && !regex_)
      return fail("mode must be text, regex, files or symbols");
    if (!symbols_ && !files_ && query_.empty()) return fail("A nonempty query is required for text or regex search");
    if (glob_.size() > 256 || query_.size() > 1024) return fail("Narrow the search pattern");
    offset_ = static_cast<size_t>(std::clamp(in_["offset"].as_num(), 0., 1e9));
    found_ = regex_ ? offset_ : 0;  // ripgrep leaves those out itself
    return {};
  }

  bool cancelled() const { return ctx_.cancel && ctx_.cancel->load(); }
  bool wanted(const std::string& path) const { return glob_.empty() || !fnmatch(glob_.c_str(), path.c_str(), 0); }

  // The cached list is current (a replaced file moves its folder's guard stamp) and contents are read live.
  // Refresh stamps only where staleness could hide a file: regex hits are checked against the stamp, and a file
  // that shrank under the size cap must not stay skipped.
  void restamp(Snapshot& snapshot) const {
    for (auto& [path, stamp] : snapshot.files)
      if ((regex_ || stamp.size > kMaxFileBytes) && wanted(path))
        stamp = lstat_stamp(std::filesystem::path(ctx_.cwd) / path);
  }

  bool in_secret_place(const std::string& path) {
    const std::filesystem::path rel(path);
    const std::string parent = rel.parent_path().string();
    auto it = sensitive_.find(parent);
    if (it == sensitive_.end())
      it = sensitive_.emplace(parent, sensitive_folder(std::filesystem::path(ctx_.cwd) / parent, ctx_.cwd)).first;
    return it->second || secret_file_name(rel.parent_path().filename().string(), rel.filename().string());
  }

  // Whether to look at a file, counting what is left out for its size and stopping at the scan limit.
  bool eligible(const std::string& path, const FileStamp& stamp) {
    if (!S_ISREG(stamp.mode) || !wanted(path) || in_secret_place(path)) return false;
    if (files_) return true;
    if (stamp.size > kMaxFileBytes) {
      ++skipped_;
      return false;
    }
    if ((scanned_ += stamp.size) > kMaxScanBytes) {
      bounded_ = true;
      return false;
    }
    return true;
  }

  ToolResult run_ripgrep(const Snapshot& snapshot) {
    std::vector<std::string> paths;
    for (const auto& [path, stamp] : snapshot.files) {
      if (cancelled()) return fail("Search cancelled");
      if (eligible(path, stamp)) paths.push_back(path);
      if (bounded_) break;
    }
    locations_ = regex_search(ctx_, query_, paths, offset_);
    if (!locations_.error.empty()) return fail(locations_.error);
    return {};
  }

  // Counts a hit and says whether it belongs in this reply: not before the offset, and only while there is room.
  // `header` is what the hit costs besides itself. False from the second part means the reply is full.
  bool admit(const Value& row, size_t header, bool& keep) {
    keep = false;
    if (found_++ < offset_) return true;
    const size_t cost = row.dump().size() + 1 + header;
    if (used_ && used_ + cost > kSearchBytes) {
      more_ = true;
      --found_;
      return false;
    }
    used_ += cost;
    keep = true;
    return true;
  }

  void list_file(const std::string& path) {
    if (path.find(query_) == std::string::npos) return;
    bool keep = false;
    admit(Value(path), 0, keep);
    if (keep) groups_.push_back(path);
  }

  bool readable(const std::string& path, std::string& data) {
    std::string error;
    if (!read_all(std::filesystem::path(ctx_.cwd) / path, data, error)) {
      ++skipped_;
      return false;
    }
    return data.find('\0') == data.npos;
  }

  // Ripgrep's line numbers only fit the version it read. A file that has changed since is skipped, and its
  // matches count as seen so next_offset still lines up with ripgrep's.
  void scan_matches(const std::string& path, const FileStamp& stamp, const Lines& hits) {
    if (stamp_of((std::filesystem::path(ctx_.cwd) / path).string()) != stamp) {
      found_ += hits.size();
      if (changed_.size() < 8) changed_.emplace_back(path);
      return;
    }
    std::string data;
    if (!readable(path, data)) {
      found_ += hits.size();
      return;
    }
    scan(path, data, [&](long n, View line, View& field) {
      const auto hit = hits.find(n);
      if (hit == hits.end()) return View::npos;
      field = line;
      return static_cast<size_t>(hit->second);
    });
  }

  // Text and symbol searches read the current file.
  void scan_text(const std::string& path) {
    std::string data;
    if (!readable(path, data)) return;
    scan(path, data, [&](long, View line, View& field) {
      field = symbols_ ? declaration(line) : line;
      if (symbols_ && field.empty()) return View::npos;
      return field.find(query_);
    });
  }

  // `locate` gives where in a line the match is, and the part of the line it was looked for in.
  template <class Locate>
  void scan(const std::string& path, View data, Locate locate) {
    Array hits;
    FunctionScope scope;
    lines(data, [&](long n, View line) {
      if ((n & 1023) == 0 && cancelled()) return false;
      scope.visit(n, line);
      View field;
      const size_t pos = locate(n, line, field);
      if (pos == View::npos || pos > line.size()) return true;
      Array row = excerpt(n, line, !symbols_ && pos > 60 ? pos - 60 : 0);
      scope.annotate(n, row);
      const size_t header = hits.empty() ? Value(path).dump().size() + 28 : 0;  // the file's own entry
      Value hit(std::move(row));
      bool keep = false;
      const bool room = admit(hit, header, keep);
      if (keep) hits.push_back(std::move(hit));
      return room;
    });
    if (!hits.empty()) groups_.emplace_back(Object{{"path", path}, {"matches", std::move(hits)}});
  }

  static Array excerpt(long n, View line, size_t from) {
    const View snippet = line.substr(from, 240);
    return Array{n, (from ? "…" : "") + std::string(trim(snippet)) + (from + snippet.size() < line.size() ? "…" : "")};
  }

  ToolResult reply() {
    Value result(Object{{"results", std::move(groups_)}});
    if (more_ || locations_.more) result.set("next_offset", found_);
    if (bounded_) result.set("partial", "Scan limit reached. Narrow glob.");
    if (skipped_) result.set("large_or_unreadable", skipped_);
    if (!changed_.empty()) result.set("changed_during_search", Value(std::move(changed_)));
    return {result.dump()};
  }

  const Value& in_;
  const ToolContext& ctx_;
  bool files_ = false, symbols_ = false, regex_ = false;
  std::string query_, glob_;
  size_t offset_ = 0, found_ = 0, used_ = 0, scanned_ = 0, skipped_ = 0;
  bool more_ = false, bounded_ = false;
  RegexHits locations_;
  Array groups_, changed_;  // changed_: regex mode, files that changed after ripgrep read them
  std::map<std::string, bool> sensitive_;  // per folder, not per file
};

}  // namespace

ToolResult search_workspace(const Value& in, const ToolContext& ctx) { return Search(in, ctx).run(); }

}  // namespace ax
