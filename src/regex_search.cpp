#include "regex_search.hpp"
#include "run_process.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <filesystem>

namespace ax {
RegexHits regex_search(const ToolContext& ctx, const std::string& pattern,
                       const std::vector<std::string>& paths, size_t offset) {
  RegexHits hits;
  const std::string rg = which("rg");
  if (rg.empty() || !std::filesystem::path(rg).is_absolute()) {
    hits.error = "Regex mode needs ripgrep (rg) on PATH. Use text mode for literal search.";
    return hits;
  }
  if (pattern.find('\0') != pattern.npos) {
    hits.error = "NUL in regex pattern";
    return hits;
  }
  // One worker keeps matches in argument order. No shell, ripgrep config, directory
  // traversal or pattern-derived options. -M bounds line output even on generated files.
  const std::vector<std::string> options{rg, "--no-config", "-j1", "--color=never", "--no-heading",
      "--with-filename", "--null", "--line-number", "--column", "-M1", "-e", pattern, "--"};
  size_t index = 0, retained = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (index < paths.size()) {
    auto args = options;
    size_t bytes = 0;
    while (index < paths.size() && bytes < 48000 && args.size() < 512) {
      args.push_back("./" + paths[index++]);
      bytes += args.back().size() + 1;
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now()).count();
    if (ms <= 0) { hits.error = "Regex search timed out. Narrow glob."; break; }
    std::string pending;
    auto result = run_process(args, ctx.cwd, ms, ctx.cancel, {}, [&](std::string_view chunk) {
      pending += chunk;
      size_t pos = 0;
      while (pos < pending.size()) {
        size_t nul = pending.find('\0', pos);
        if (nul == pending.npos) break;
        size_t end = pending.find('\n', nul + 1);
        if (end == pending.npos) break;
        const std::string path = pending.substr(pos, nul - pos);
        const auto* last = pending.data() + end;
        long line = 0;
        size_t column = 0;
        auto a = std::from_chars(pending.data() + nul + 1, last, line);
        if (!path.starts_with("./") || a.ec != std::errc{} || a.ptr == last || *a.ptr != ':') {
          hits.error = "Unexpected ripgrep output. Check file permissions and pattern.";
          return false;
        }
        auto b = std::from_chars(a.ptr + 1, last, column);
        if (b.ec != std::errc{} || !column || b.ptr == last || *b.ptr != ':') {
          hits.error = "Missing ripgrep match column.";
          return false;
        }
        if (offset) --offset;
        else if (++retained > 512) {
          hits.more = true;
          return false;
        } else hits.by_path[path.substr(2)][line] = column - 1;
        pos = end + 1;
      }
      pending.erase(0, pos);
      if (pending.size() > 16384) { hits.error = "Unexpected ripgrep output."; return false; }
      return true;
    });
    if (!hits.error.empty() || hits.more) break;
    if (result.interrupted) hits.error = "Search cancelled";
    else if (result.timed_out) hits.error = "Regex search timed out. Narrow glob.";
    else if (!result.spawn_error.empty()) hits.error = result.spawn_error;
    else if (result.code > 1 || result.code < 0 || !pending.empty())
      hits.error = "ripgrep failed: " + clip_text(visible(pending), 600);
    if (!hits.error.empty()) break;
  }
  return hits;
}
}
