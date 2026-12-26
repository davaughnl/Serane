#include "syntax_checks.hpp"
#include "json.hpp"
#include "path_policy.hpp"
#include "run_process.hpp"
#include "tools.hpp"
#include "util.hpp"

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

bool is_header(const std::string& ext) {
  static const std::set<std::string> headers = {".h", ".hh", ".hpp", ".hxx", ".h++", ".inl", ".ipp"};
  return headers.count(ext) > 0;
}
bool is_c_family(const std::string& ext) {
  static const std::set<std::string> sources = {".c", ".cc", ".cpp", ".cxx", ".c++", ".m", ".mm"};
  return sources.count(ext) > 0 || is_header(ext);
}

// Splits a compile_commands.json "command" string the way a shell would quote it.
std::vector<std::string> split_command(const std::string& s) {
  std::vector<std::string> out;
  std::optional<std::string> word;  // present even when empty, so that "" is still a word
  char quote = 0;
  const auto add = [&](char c) {
    if (!word) word.emplace();
    word->push_back(c);
  };
  const auto finish = [&] {
    if (word) out.push_back(*std::move(word));
    word.reset();
  };
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (quote && c == quote) {
      quote = 0;
    } else if (c == '\\' && quote != '\'' && i + 1 < s.size()) {
      add(s[++i]);
    } else if (quote) {
      add(c);
    } else if (c == '\'' || c == '"') {
      quote = c;
      if (!word) word.emplace();
    } else if (c == ' ' || c == '\t' || c == '\n') {
      finish();
    } else {
      add(c);
    }
  }
  finish();
  return out;
}

// Where compile_commands.json may be: cwd, then its build-looking subdirectories in name order.
std::vector<std::string> database_paths(const std::string& cwd) {
  std::vector<std::string> paths = {(fs::path(cwd) / "compile_commands.json").string()};
  std::error_code ec;
  for (fs::directory_iterator it(cwd, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
       it.increment(ec)) {
    const std::string name = it->path().filename().string();
    if (it->is_directory(ec) && (name.starts_with("build") || name.starts_with("cmake-build-") || name == "out"))
      paths.push_back((it->path() / "compile_commands.json").string());
  }
  std::sort(paths.begin() + 1, paths.end());
  return paths;
}

SyntaxChecks::CompileEntry read_entry(const json::Value& e) {
  SyntaxChecks::CompileEntry entry;
  entry.directory = e["directory"].as_str();
  fs::path file(e["file"].as_str());
  if (file.is_relative()) file = fs::path(entry.directory) / file;
  entry.file = file.lexically_normal().string();
  if (!e["arguments"].is_array()) {
    entry.args = split_command(e["command"].as_str());
    return entry;
  }
  for (const json::Value& arg : e["arguments"].items()) entry.args.push_back(arg.as_str());
  return entry;
}

bool read_database(const std::string& path, const std::string& cwd, json::Value& db) {
  std::error_code ec;
  std::string text;
  return fs::exists(path, ec) && !sensitive_file(path, cwd) && read_text(path, text) && json::try_parse(text, db) &&
         db.is_array();
}

// The entries of the first database that has any.
std::vector<SyntaxChecks::CompileEntry> load_database(const std::vector<std::string>& paths, const std::string& cwd) {
  std::vector<SyntaxChecks::CompileEntry> out;
  for (const std::string& path : paths) {
    json::Value db;
    if (!read_database(path, cwd, db)) continue;
    for (const json::Value& e : db.items())
      if (auto entry = read_entry(e); !entry.args.empty()) out.push_back(std::move(entry));
    if (!out.empty()) break;
  }
  return out;
}

// Only the error lines: compilers repeat context the model doesn't need.
std::string summarize_diagnostics(const std::string& out, const std::string& label) {
  std::string errors;
  size_t count = 0;
  std::istringstream lines(out);
  for (std::string line; std::getline(lines, line);)
    if (line.find(": error:") != line.npos || line.find(": fatal error:") != line.npos)
      if (++count <= kMaxCheckErrors) errors += "\n" + clip_note(line, 300);
  if (!count) return "";
  std::string s = "[serane check] " + label + ": " + std::to_string(count) + (count == 1 ? " error" : " errors") + errors;
  if (count > kMaxCheckErrors) s += "\n… " + std::to_string(count - kMaxCheckErrors) + " more";
  return s;
}

// The result for a checker that never gave an answer, if it didn't.
std::optional<CheckResult> no_answer(const ProcResult& r) {
  if (r.interrupted) return CheckResult{CheckStatus::Cancelled, "[serane check] cancelled"};
  if (r.timed_out) return CheckResult{CheckStatus::TimedOut, "[serane check] timed out"};
  if (!r.spawn_error.empty() || r.code == 127)
    return CheckResult{CheckStatus::Skipped, "[serane check] skipped: checker unavailable"};
  return std::nullopt;
}

// The entry for this file, or else a neighbour's, or any: headers and new files borrow flags.
const SyntaxChecks::CompileEntry& flags_for(const std::vector<SyntaxChecks::CompileEntry>& db, const std::string& path,
                                            bool& borrowed) {
  const auto own = std::ranges::find(db, path, &SyntaxChecks::CompileEntry::file);
  borrowed = own == db.end();
  if (!borrowed) return *own;
  const std::string dir = fs::path(path).parent_path().string();
  const auto near = std::ranges::find_if(db, [&](const auto& e) { return fs::path(e.file).parent_path().string() == dir; });
  return near == db.end() ? db.front() : *near;
}

// Never run the compiler path from the database, only a known compiler name from PATH.
std::string compiler_for(const SyntaxChecks::CompileEntry& entry, bool c_source) {
  static const std::set<std::string> known = {"c++", "g++", "clang++", "cc", "gcc", "clang"};
  const std::string name = fs::path(entry.args[0]).filename().string();
  if (known.count(name)) return name;
  return c_source ? "cc" : "c++";
}

std::string passed_note(const std::string& compiler, std::chrono::steady_clock::time_point since) {
  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count();
  char buf[64];
  std::snprintf(buf, sizeof buf, "[serane check] syntax ok (%s -fsyntax-only, %.1fs)", compiler.c_str(), s);
  return buf;
}

std::string failed_note(const std::string& compiler, const std::string& output) {
  const std::string summary = summarize_diagnostics(output, compiler + " -fsyntax-only");
  if (!summary.empty()) return summary;
  return "[serane check] " + compiler + " -fsyntax-only failed:\n" + clip_note(output);
}

CheckResult check_c_family(SyntaxChecks& checks, const std::string& path, const std::string& ext, const std::string& cwd,
                           const std::atomic<bool>* cancel, long timeout_ms) {
  const auto& db = checks.compile_database(cwd);
  if (db.empty()) return {CheckStatus::Skipped, "[serane check] skipped: no compile_commands.json entries"};
  bool borrowed = false;
  const SyntaxChecks::CompileEntry& entry = flags_for(db, path, borrowed);
  const bool c_source = lower_extension(entry.file) == ".c";
  const std::string compiler = compiler_for(entry, c_source);

  std::vector<std::string> argv = {compiler, "-fsyntax-only"};
  const std::vector<std::string> flags = safe_compile_flags(entry.args);
  argv.insert(argv.end(), flags.begin(), flags.end());
  argv.push_back("-fdiagnostics-color=never");
  if (is_header(ext)) argv.insert(argv.end(), {"-x", ext == ".h" && c_source ? "c-header" : "c++-header"});
  argv.push_back(path);

  const std::string caveat =
      borrowed ? "\n(flags borrowed from " + fs::path(entry.file).filename().string() +
                     "; this file has no compile_commands.json entry, so the result may be wrong)"
               : "";
  const auto started = std::chrono::steady_clock::now();
  const ProcResult r = run_process(argv, entry.directory.empty() ? cwd : entry.directory, timeout_ms, cancel);
  if (auto none = no_answer(r)) return *none;
  if (r.code == 0) return {CheckStatus::Passed, passed_note(compiler, started) + caveat};
  return {CheckStatus::Failed, failed_note(compiler, r.output) + caveat};
}

CheckResult check_json(const std::string& path) {
  std::string text, error;
  if (!read_text(path, text)) return {CheckStatus::Skipped, "[serane check] skipped: file cannot be read"};
  json::Value v;
  if (json::try_parse(text, v, &error)) return {CheckStatus::Passed, "[serane check] valid JSON"};
  return {CheckStatus::Failed, "[serane check] invalid JSON: " + clip_note(error, 300)};
}

struct ToolCheck {
  const char* label;
  std::vector<std::string> argv;  // the file path is appended
};

const ToolCheck* tool_check_for(const std::string& ext) {
  static const char* kPy =
      "import ast,sys\n"
      "p=sys.argv[1]\n"
      "try: ast.parse(open(p,'rb').read(),p)\n"
      "except SyntaxError as e:\n"
      "  print(f'{p}:{e.lineno}:{e.offset}: error: {e.msg}'); sys.exit(1)\n";
  static const ToolCheck python{"python ast", {"python3", "-I", "-c", kPy}}, bash{"bash -n", {"bash", "-n"}},
      node{"node --check", {"node", "--check"}}, gofmt{"gofmt -e", {"gofmt", "-e", "-l"}},
      ruby{"ruby -c", {"ruby", "-c"}}, php{"php -l", {"php", "-l"}};
  static const std::map<std::string, const ToolCheck*> by_extension = {
      {".py", &python}, {".pyi", &python}, {".sh", &bash}, {".bash", &bash}, {".js", &node},
      {".mjs", &node},  {".cjs", &node},   {".go", &gofmt}, {".rb", &ruby},  {".php", &php}};
  const auto it = by_extension.find(ext);
  return it == by_extension.end() ? nullptr : it->second;
}

CheckResult run_tool_check(const ToolCheck& check, const std::string& path, const std::string& cwd,
                           const std::atomic<bool>* cancel, long timeout_ms) {
  std::vector<std::string> argv = check.argv;
  const std::string rel = fs::path(path).lexically_relative(cwd).string();
  argv.push_back(rel.empty() || rel.starts_with("..") ? path : "./" + rel);  // "./": never parsed as an option
  const ProcResult r = run_process(argv, cwd, timeout_ms, cancel);
  if (auto none = no_answer(r)) return *none;
  if (r.code == 0) return {CheckStatus::Passed, std::string("[serane check] syntax ok (") + check.label + ")"};
  return {CheckStatus::Failed,
          std::string("[serane check] ") + check.label + " reports a syntax error:\n" + clip_note(r.output)};
}

// Picks the checker for the file, unless it must not or need not run.
CheckResult run_check(SyntaxChecks& checks, const std::string& path, const std::string& cwd,
                      const std::atomic<bool>* cancel, long timeout_ms) {
  if (sensitive_file(path, cwd)) return {CheckStatus::Skipped, "[serane check] skipped: sensitive or outside-workspace path"};
  if (cancel && cancel->load()) return {CheckStatus::Cancelled, "[serane check] cancelled"};
  const std::string ext = lower_extension(path);
  if (ext == ".json") return check_json(path);
  if (is_c_family(ext)) return check_c_family(checks, path, ext, cwd, cancel, timeout_ms);
  if (const ToolCheck* check = tool_check_for(ext)) return run_tool_check(*check, path, cwd, cancel, timeout_ms);
  return {CheckStatus::Skipped, "[serane check] skipped: no parse-only checker for " +
                                    (ext.empty() ? std::string("files without an extension") : ext)};
}

}  // namespace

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
               std::any_of(std::begin(joined), std::end(joined), [&](const char* p) { return a.starts_with(p); })) {
      out.push_back(a);
    }
  }
  return out;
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
  const std::vector<std::string> paths = database_paths(cwd);
  std::map<std::string, FileStamp> stamps;
  for (const std::string& path : paths) stamps[path] = stamp_of(path);
  if (cwd != cwd_ || stamps != database_files_) entries_ = load_database(paths, cwd);
  database_files_ = std::move(stamps);
  cwd_ = cwd;
  return entries_;
}

void SyntaxChecks::clear() {
  cwd_.clear();
  database_files_.clear();
  entries_.clear();
}

CheckResult SyntaxChecks::run(const std::string& path, const std::string& cwd,
                              const std::atomic<bool>* cancel, long timeout_ms) {
  const auto start = std::chrono::steady_clock::now();
  const auto version = stamp_of(path);
  CheckResult result = run_check(*this, path, cwd, cancel, timeout_ms);
  result.version = version;
  const bool answered = result.status == CheckStatus::Passed || result.status == CheckStatus::Failed;
  result.workspace_dependent = answered && is_c_family(lower_extension(path));
  result.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
  if (stamp_of(path) == version) return result;
  result.status = CheckStatus::Stale;
  result.note = "[serane check] stale: file changed while the checker ran; check again";
  return result;
}

}  // namespace ax
