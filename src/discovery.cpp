#include "discovery.hpp"
#include "file_io.hpp"
#include "path_policy.hpp"
#include "regex_search.hpp"
#include "workspace.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fnmatch.h>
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
  const auto snapshot = take_snapshot(ctx.cwd, ctx.cancel);
  if (!snapshot.ok) return fail(snapshot.problem);
  Array groups;
  size_t found = regex ? offset : 0, used = 0, scanned = 0, skipped = 0;
  Array changed;  // regex mode: files that changed after ripgrep read them
  bool more = false, bounded = false;
  auto eligible = [&](const auto& path, const auto& stamp) {
    if (!S_ISREG(stamp.mode) || (!glob.empty() && fnmatch(glob.c_str(), path.c_str(), 0))) return false;
    if (sensitive_path(std::filesystem::path(ctx.cwd) / path, ctx.cwd, false, "", false)) return false;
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
