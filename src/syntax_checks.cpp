#include "syntax_checks.hpp"
#include "tools.hpp"
#include "json.hpp"
#include "path_policy.hpp"
#include "run_process.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>

namespace fs = std::filesystem;
namespace ax {
namespace {
constexpr size_t kMaxCheckErrors = 8;
std::string lower_ext(const std::string& path) {
  std::string e = fs::path(path).extension().string();
  std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return e;
}

bool read_text(const std::string& path, std::string& out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  out.clear();
  char buffer[8192];
  while (f.read(buffer, sizeof buffer) || f.gcount()) {
    if (out.size() + static_cast<size_t>(f.gcount()) > (16 << 20)) return false;
    out.append(buffer, static_cast<size_t>(f.gcount()));
  }
  return f.eof();
}

std::string clip_note(std::string s, size_t max = 1500) {
  while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
  if (s.size() > max) s = s.substr(0, max) + " …";
  return s;
}

std::string join(const std::vector<std::string>& v, const char* sep) {
  std::string s;
  for (size_t i = 0; i < v.size(); ++i) s += (i ? sep : "") + v[i];
  return s;
}

// ------------------------------------------------------------ C / C++ checks

bool is_c_family(const std::string& ext) {
  static const std::set<std::string> exts = {".c", ".cc", ".cpp", ".cxx", ".c++", ".m", ".mm",
                                             ".h", ".hh", ".hpp", ".hxx", ".h++", ".inl", ".ipp"};
  return exts.count(ext) > 0;
}
bool is_header(const std::string& ext) {
  return ext == ".h" || ext == ".hh" || ext == ".hpp" || ext == ".hxx" || ext == ".h++" || ext == ".inl" ||
         ext == ".ipp";
}

std::vector<std::string> split_command(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  bool have = false;
  char quote = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (quote) {
      if (c == quote) quote = 0;
      else if (c == '\\' && quote == '"' && i + 1 < s.size()) cur.push_back(s[++i]);
      else cur.push_back(c);
    } else if (c == '\'' || c == '"') {
      quote = c;
      have = true;
    } else if (c == '\\' && i + 1 < s.size()) {
      cur.push_back(s[++i]);
      have = true;
    } else if (c == ' ' || c == '\t' || c == '\n') {
      if (have || !cur.empty()) out.push_back(std::move(cur)), cur.clear();
      have = false;
    } else {
      cur.push_back(c);
    }
  }
  if (have || !cur.empty()) out.push_back(std::move(cur));
  return out;
}

// compile_commands.json in cwd or a build-looking subdirectory of it.
std::optional<std::vector<SyntaxChecks::CompileEntry>> load_compile_db(const std::string& cwd,
    std::map<std::string, FileStamp>& stamps, const std::map<std::string, FileStamp>& previous,
    bool same_cwd) {
  std::vector<std::string> candidates = {(fs::path(cwd) / "compile_commands.json").string()};
  std::error_code ec;
  std::vector<std::string> subdirs;
  for (fs::directory_iterator it(cwd, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
       it.increment(ec)) {
    std::string n = it->path().filename().string();
    if (it->is_directory(ec) && (n.rfind("build", 0) == 0 || n.rfind("cmake-build-", 0) == 0 || n == "out"))
      subdirs.push_back((it->path() / "compile_commands.json").string());
  }
  std::sort(subdirs.begin(), subdirs.end());
  candidates.insert(candidates.end(), subdirs.begin(), subdirs.end());

  for (const auto& c : candidates) stamps[c] = stamp_of(c);
  if (same_cwd && stamps == previous) return std::nullopt;
  for (const auto& c : candidates) {
    std::string text;
    if (!fs::exists(c, ec) || sensitive_file(c, cwd) || !read_text(c, text)) continue;
    json::Value db;
    if (!json::try_parse(text, db) || !db.is_array()) continue;
    std::vector<SyntaxChecks::CompileEntry> out;
    for (size_t i = 0; i < db.size(); ++i) {
      const json::Value& e = db.at(i);
      SyntaxChecks::CompileEntry ce;
      ce.directory = e["directory"].as_str();
      fs::path f(e["file"].as_str());
      if (f.is_relative()) f = fs::path(ce.directory) / f;
      ce.file = f.lexically_normal().string();
      if (e["arguments"].is_array()) {
        for (size_t j = 0; j < e["arguments"].size(); ++j) ce.args.push_back(e["arguments"].at(j).as_str());
      } else {
        ce.args = split_command(e["command"].as_str());
      }
      if (!ce.args.empty()) out.push_back(std::move(ce));
    }
    if (!out.empty()) return out;
  }
  return std::vector<SyntaxChecks::CompileEntry>{};
}

// Only extract diagnostics lines; clang/gcc repeat context we don't need.
std::string summarize_diagnostics(const std::string& out, const std::string& label) {
  std::vector<std::string> errors;
  size_t n_errors = 0;
  std::istringstream ss(out);
  for (std::string line; std::getline(ss, line);) {
    if (line.find(": error:") != std::string::npos || line.find(": fatal error:") != std::string::npos) {
      ++n_errors;
      if (errors.size() < kMaxCheckErrors) errors.push_back(clip_note(line, 300));
    }
  }
  if (n_errors == 0) return "";
  std::string s = "[pikachu check] " + label + ": " + std::to_string(n_errors) + " error" + (n_errors == 1 ? "" : "s");
  s += "\n" + join(errors, "\n");
  if (n_errors > errors.size()) s += "\n… " + std::to_string(n_errors - errors.size()) + " more";
  return s;
}

CheckResult check_c_family(SyntaxChecks& checks, const std::string& path, const std::string& ext, const std::string& cwd,
                           const std::atomic<bool>* cancel, long timeout_ms) {
  const auto& db = checks.compile_database(cwd);
  if (db.empty()) return {CheckStatus::Skipped, "[pikachu check] skipped: no compile_commands.json entries"};
  const SyntaxChecks::CompileEntry* entry = nullptr;
  for (const auto& e : db)
    if (e.file == path) { entry = &e; break; }
  const bool borrowed = !entry;
  if (!entry) {  // headers and new files: borrow flags from a neighbour
    std::string dir = fs::path(path).parent_path().string();
    for (const auto& e : db)
      if (fs::path(e.file).parent_path().string() == dir) { entry = &e; break; }
    if (!entry) entry = &db.front();
  }

  // Never run the compiler path from the database, only a known compiler name from PATH.
  std::string comp = fs::path(entry->args[0]).filename().string();
  static const std::set<std::string> known = {"c++", "g++", "clang++", "cc", "gcc", "clang"};
  bool borrowed_is_c = lower_ext(entry->file) == ".c";
  if (!known.count(comp)) comp = borrowed_is_c ? "cc" : "c++";

  std::vector<std::string> argv = {comp, "-fsyntax-only"};
  std::vector<std::string> flags = safe_compile_flags(entry->args);
  argv.insert(argv.end(), flags.begin(), flags.end());
  argv.push_back("-fdiagnostics-color=never");
  if (is_header(ext)) {
    bool c_header = ext == ".h" && borrowed_is_c;
    argv.push_back("-x");
    argv.push_back(c_header ? "c-header" : "c++-header");
  }
  argv.push_back(path);

  const std::string caveat =
      borrowed ? "\n(flags borrowed from " + fs::path(entry->file).filename().string() +
                     "; this file has no compile_commands.json entry, so the result may be wrong)"
               : "";
  auto t0 = std::chrono::steady_clock::now();
  ProcResult r = run_process(argv, entry->directory.empty() ? cwd : entry->directory, timeout_ms, cancel);
  if (r.interrupted) return {CheckStatus::Cancelled, "[pikachu check] cancelled"};
  if (r.timed_out) return {CheckStatus::TimedOut, "[pikachu check] timed out"};
  if (!r.spawn_error.empty() || r.code == 127)
    return {CheckStatus::Skipped, "[pikachu check] skipped: checker unavailable"};
  if (r.code == 0) {
    double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    char buf[64];
    std::snprintf(buf, sizeof buf, "[pikachu check] syntax ok (%s -fsyntax-only, %.1fs)", comp.c_str(), s);
    return {CheckStatus::Passed, buf + caveat};
  }
  std::string summary = summarize_diagnostics(r.output, comp + " -fsyntax-only");
  if (summary.empty()) summary = "[pikachu check] " + comp + " -fsyntax-only failed:\n" + clip_note(r.output);
  return {CheckStatus::Failed, summary + caveat};
}

// ------------------------------------------------------------ other languages

CheckResult check_json(const std::string& path) {
  std::string text;
  if (!read_text(path, text)) return {CheckStatus::Skipped, "[pikachu check] skipped: file cannot be read"};
  std::string error;
  json::Value v;
  if (json::try_parse(text, v, &error)) return {CheckStatus::Passed, "[pikachu check] valid JSON"};
  return {CheckStatus::Failed, "[pikachu check] invalid JSON: " + clip_note(error, 300)};
}

struct ToolCheck {
  const char* label;
  std::vector<std::string> argv;  // the file path is appended
};

bool tool_check_for(const std::string& ext, ToolCheck& out) {
  static const char* kPy =
      "import ast,sys\n"
      "p=sys.argv[1]\n"
      "try: ast.parse(open(p,'rb').read(),p)\n"
      "except SyntaxError as e:\n"
      "  print(f'{p}:{e.lineno}:{e.offset}: error: {e.msg}'); sys.exit(1)\n";
  if (ext == ".py" || ext == ".pyi") out = {"python ast", {"python3", "-I", "-c", kPy}};
  else if (ext == ".sh" || ext == ".bash") out = {"bash -n", {"bash", "-n"}};
  else if (ext == ".js" || ext == ".mjs" || ext == ".cjs") out = {"node --check", {"node", "--check"}};
  else if (ext == ".go") out = {"gofmt -e", {"gofmt", "-e", "-l"}};
  else if (ext == ".rb") out = {"ruby -c", {"ruby", "-c"}};
  else if (ext == ".php") out = {"php -l", {"php", "-l"}};
  else return false;
  return true;
}

}  // namespace

// ------------------------------------------------------------ public helpers

std::vector<std::string> safe_compile_flags(const std::vector<std::string>& args) {
  // Flags followed by a value, kept.
  static const std::set<std::string> keep_pair = {"-I", "-isystem", "-iquote", "-idirafter", "-D", "-U",
                                                  "-include", "-F", "-isysroot", "-target", "-arch"};
  // Flags followed by a value, dropped together with it.
  static const std::set<std::string> drop_pair = {"-Xclang", "-Xpreprocessor", "-Xlinker", "-Xassembler", "-mllvm",
                                                  "-o", "-x", "-MF", "-MT", "-MQ", "-MJ"};
  static const std::set<std::string> exact = {
      "-pthread", "-ansi", "-fexceptions", "-fno-exceptions", "-frtti", "-fno-rtti", "-fPIC", "-fpic", "-fPIE",
      "-fpie", "-fsigned-char", "-funsigned-char", "-fshort-enums", "-ffreestanding", "-fms-extensions",
      "-fpermissive", "-fblocks", "-fobjc-arc", "-fopenmp", "-fcoroutines", "-fconcepts", "-fchar8_t",
      "-fno-char8_t", "-m32", "-m64", "-msse4.1", "-msse4.2", "-mavx", "-mavx2", "-mfma"};
  // Flags with the value attached; none of these can name code to load or a file to write.
  static const char* const joined[] = {"-I", "-isystem", "-iquote", "-D", "-U", "-F", "-std=", "--std=",
                                       "-stdlib=", "--sysroot=", "--target=", "-march=", "-mcpu=",
                                       "-mmacosx-version-min="};
  std::vector<std::string> out;
  for (size_t i = 1; i < args.size(); ++i) {
    const std::string& a = args[i];
    if (drop_pair.count(a)) {
      ++i;
    } else if (keep_pair.count(a)) {
      if (++i < args.size() && !args[i].empty() && args[i][0] != '@') {
        out.push_back(a);
        out.push_back(args[i]);
      }
    } else if (exact.count(a) ||
               std::any_of(std::begin(joined), std::end(joined), [&](const char* p) { return a.rfind(p, 0) == 0; })) {
      out.push_back(a);
    }
  }
  return out;
}

static CheckResult run_check(SyntaxChecks& checks, const std::string& abs_path, const std::string& cwd,
                             const std::atomic<bool>* cancel, long timeout_ms) {
  std::string ext = lower_ext(abs_path);
  if (ext == ".json") return check_json(abs_path);
  if (is_c_family(ext)) return check_c_family(checks, abs_path, ext, cwd, cancel, timeout_ms);
  ToolCheck tc;
  if (!tool_check_for(ext, tc)) return {CheckStatus::Skipped, "[pikachu check] skipped: no parse-only checker for " +
      (ext.empty() ? std::string("files without an extension") : ext)};
  std::string rel = fs::path(abs_path).lexically_relative(cwd).string();
  tc.argv.push_back(rel.empty() || rel.rfind("..", 0) == 0 ? abs_path : "./" + rel);  // "./": never parsed as an option
  ProcResult r = run_process(tc.argv, cwd, timeout_ms, cancel);
  if (r.interrupted) return {CheckStatus::Cancelled, "[pikachu check] cancelled"};
  if (r.timed_out) return {CheckStatus::TimedOut, "[pikachu check] timed out"};
  if (!r.spawn_error.empty() || r.code == 127)
    return {CheckStatus::Skipped, "[pikachu check] skipped: checker unavailable"};
  if (r.code == 0) return {CheckStatus::Passed, std::string("[pikachu check] syntax ok (") + tc.label + ")"};
  return {CheckStatus::Failed, std::string("[pikachu check] ") + tc.label + " reports a syntax error:\n" + clip_note(r.output)};
}

const char* check_status_name(CheckStatus status) {
  switch (status) {
    case CheckStatus::Passed: return "passed";
    case CheckStatus::Failed: return "failed";
    case CheckStatus::Skipped: return "skipped";
    case CheckStatus::TimedOut: return "timed_out";
    case CheckStatus::Cancelled: return "cancelled";
    case CheckStatus::Stale: return "stale";
  }
  return "skipped";
}

const std::vector<SyntaxChecks::CompileEntry>& SyntaxChecks::compile_database(const std::string& cwd) {
  std::map<std::string, FileStamp> stamps;
  if (auto loaded = load_compile_db(cwd, stamps, database_files_, cwd == cwd_)) entries_ = std::move(*loaded);
  database_files_ = std::move(stamps);
  cwd_ = cwd;
  return entries_;
}

void SyntaxChecks::clear() { cwd_.clear(); database_files_.clear(); entries_.clear(); }

CheckResult SyntaxChecks::run(const std::string& path, const std::string& cwd,
                              const std::atomic<bool>* cancel, long timeout_ms) {
  const auto start = std::chrono::steady_clock::now();
  const auto version = stamp_of(path);
  CheckResult result = sensitive_file(path, cwd) ? CheckResult{CheckStatus::Skipped, "[pikachu check] skipped: sensitive or outside-workspace path"}
                       : cancel && cancel->load() ? CheckResult{CheckStatus::Cancelled, "[pikachu check] cancelled"}
                                               : run_check(*this, path, cwd, cancel, timeout_ms);
  result.version = version;
  result.workspace_dependent = is_c_family(lower_ext(path)) &&
      (result.status == CheckStatus::Passed || result.status == CheckStatus::Failed);
  result.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
  if (stamp_of(path) != version) {
    result.status = CheckStatus::Stale;
    result.note = "[pikachu check] stale: file changed while the checker ran; check again";
  }
  return result;
}

}  // namespace ax
