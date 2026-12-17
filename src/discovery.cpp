#include "discovery.hpp"
#include "file_io.hpp"
#include "path_policy.hpp"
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
  const bool files = mode == "files", symbols = mode == "symbols";
  const auto& query = in["query"].as_str();
  const auto& glob = in["glob"].as_str();
  for (const char* key : {"mode", "glob", "query"})
    if (in.find(key) && !in[key].is_string()) return fail(std::string(key) + " must be a string");
  if (!mode.empty() && mode != "text" && !files && !symbols) return fail("mode must be text, files or symbols");
  if (!symbols && !files && query.empty()) return fail("A literal query is required for text search");
  if (glob.size() > 256 || query.size() > 1024) return fail("Narrow the search pattern");
  const size_t offset = static_cast<size_t>(std::clamp(in["offset"].as_num(), 0., 1e9));
  const auto snapshot = take_snapshot(ctx.cwd, ctx.cancel);
  if (!snapshot.ok) return fail(snapshot.problem);
  Array groups;
  size_t found = 0, used = 0, scanned = 0, skipped = 0;
  bool more = false, bounded = false;
  for (const auto& [path, stamp] : snapshot.files) {
    if (ctx.cancel && ctx.cancel->load()) return fail("Search cancelled");
    if (!S_ISREG(stamp.mode) || (!glob.empty() && fnmatch(glob.c_str(), path.c_str(), 0))) continue;
    const auto full = std::filesystem::path(ctx.cwd) / path;
    if (sensitive_path(full, ctx.cwd, false, "", false)) continue;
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
      if (stamp.size > (4 << 20)) { ++skipped; continue; }
      if ((scanned += stamp.size) > (128 << 20)) { bounded = true; break; }
      std::string data, error;
      if (!read_all(full, data, error)) { ++skipped; continue; }
      if (data.find('\0') != data.npos) continue;
      lines(data, [&](long n, View line) {
        if ((n & 1023) == 0 && ctx.cancel && ctx.cancel->load()) return false;
        const View field = symbols ? declaration(line) : line;
        if (symbols && field.empty()) return true;
        const auto pos = field.find(query);
        if (pos == View::npos) return true;
        const size_t from = !symbols && pos > 60 ? pos - 60 : 0;
        auto snippet = line.substr(from, 240);
        return add(Value(Array{n, (from ? "…" : "") + std::string(trim(snippet)) +
                                  (from + snippet.size() < line.size() ? "…" : "")}));
      });
      if (!hits.empty()) groups.emplace_back(Object{{"path", path}, {"matches", std::move(hits)}});
    }
    if (more) break;
  }
  if (ctx.cancel && ctx.cancel->load()) return fail("Search cancelled");
  Value result(Object{{"results", std::move(groups)}});
  if (more) result.set("next_offset", found);
  if (bounded) result.set("partial", "Scan limit reached. Narrow glob.");
  if (skipped) result.set("large_or_unreadable", skipped);
  return {result.dump()};
}
}
