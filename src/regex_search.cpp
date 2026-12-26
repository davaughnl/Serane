// Regex mode of the search tool, run by ripgrep over the files the caller already chose.
#include "regex_search.hpp"

#include <charconv>
#include <chrono>
#include <filesystem>

#include "run_process.hpp"

namespace ax {
namespace {

constexpr size_t kMaxHits = 512;

// Consumes the complete "path\0line:column:text" records in `pending`. False to stop ripgrep.
bool consume(std::string& pending, size_t& skip, size_t& kept, RegexHits& hits) {
  size_t pos = 0;
  while (pos < pending.size()) {
    const size_t nul = pending.find('\0', pos);
    if (nul == std::string::npos) break;
    const size_t end = pending.find('\n', nul + 1);
    if (end == std::string::npos) break;
    const std::string path = pending.substr(pos, nul - pos);
    const char* last = pending.data() + end;
    long line = 0;
    size_t column = 0;
    const auto a = std::from_chars(pending.data() + nul + 1, last, line);
    if (!path.starts_with("./") || a.ec != std::errc{} || a.ptr == last || *a.ptr != ':') {
      hits.error = "Unexpected ripgrep output. Check file permissions and pattern.";
      return false;
    }
    const auto b = std::from_chars(a.ptr + 1, last, column);
    if (b.ec != std::errc{} || !column || b.ptr == last || *b.ptr != ':') {
      hits.error = "Missing ripgrep match column.";
      return false;
    }
    if (skip) {
      --skip;
    } else if (++kept > kMaxHits) {
      hits.more = true;
      return false;
    } else {
      hits.by_path[path.substr(2)][line] = column - 1;
    }
    pos = end + 1;
  }
  pending.erase(0, pos);
  if (pending.size() <= 16384) return true;
  hits.error = "Unexpected ripgrep output.";
  return false;
}

}  // namespace

RegexHits regex_search(const ToolContext& ctx, const std::string& pattern,
                       const std::vector<std::string>& paths, size_t offset) {
  using Clock = std::chrono::steady_clock;
  constexpr const char* kTimedOut = "Regex search timed out. Narrow glob.";
  RegexHits hits;
  const std::string rg = which("rg");
  if (rg.empty() || !std::filesystem::path(rg).is_absolute()) {
    hits.error = "Regex mode needs ripgrep (rg) on PATH. Use text mode for literal search.";
    return hits;
  }
  if (pattern.find('\0') != std::string::npos) {
    hits.error = "NUL in regex pattern";
    return hits;
  }
  // One worker keeps matches in argument order. No shell, ripgrep config, directory traversal or
  // pattern-derived options. -M bounds line output even on generated files.
  const std::vector<std::string> options{rg, "--no-config", "-j1", "--color=never", "--no-heading",
      "--with-filename", "--null", "--line-number", "--column", "-M1", "-e", pattern, "--"};
  size_t index = 0, kept = 0;
  const auto deadline = Clock::now() + std::chrono::seconds(10);
  while (index < paths.size() && hits.error.empty() && !hits.more) {
    auto args = options;
    for (size_t bytes = 0; index < paths.size() && bytes < 48000 && args.size() < 512;) {
      args.push_back("./" + paths[index++]);
      bytes += args.back().size() + 1;
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    if (ms <= 0) {
      hits.error = kTimedOut;
      break;
    }
    std::string pending;
    const auto result = run_process(args, ctx.cwd, ms, ctx.cancel, {}, [&](std::string_view chunk) {
      pending += chunk;
      return consume(pending, offset, kept, hits);
    });
    if (!hits.error.empty() || hits.more) break;
    if (result.interrupted) hits.error = "Search cancelled";
    else if (result.timed_out) hits.error = kTimedOut;
    else if (!result.spawn_error.empty()) hits.error = result.spawn_error;
    else if (result.code > 1 || result.code < 0 || !pending.empty())
      hits.error = "ripgrep failed: " + clip_text(visible(pending), 600);
  }
  return hits;
}

}  // namespace ax
