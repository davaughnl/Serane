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
#include <utility>

namespace fs = std::filesystem;
namespace ax {
namespace {
constexpr size_t kMaxCheckErrors = 8;
constexpr size_t kMaxFileBytes = 16 << 20;

// ---- What a check says ----

CheckResult result_of(CheckStatus status, const std::string& text) { return {status, "[serane check] " + text}; }
CheckResult skipped(const std::string& why) { return result_of(CheckStatus::Skipped, "skipped: " + why); }

std::string clip_note(std::string s, size_t max = 1500) {
  s.erase(s.find_last_not_of("\n ") + 1);
  if (s.size() > max) s = s.substr(0, max) + " …";
  return s;
}

bool is_error_line(const std::string& line) {
  return line.find(": error:") != line.npos || line.find(": fatal error:") != line.npos;
}

// Only the error lines: compilers repeat context the model doesn't need.
std::string summarize_diagnostics(const std::string& out, const std::string& label) {
  std::string errors;
  size_t count = 0;
  std::istringstream lines(out);
  for (std::string line; std::getline(lines, line);) {
    if (!is_error_line(line)) continue;
    if (++count <= kMaxCheckErrors) errors += "\n" + clip_note(line, 300);
  }
  if (!count) return "";
  std::string s = "[serane check] " + label + ": " + std::to_string(count) + (count == 1 ? " error" : " errors") + errors;
  if (count > kMaxCheckErrors) s += "\n… " + std::to_string(count - kMaxCheckErrors) + " more";
  return s;
}

// The result for a checker that never gave an answer, if it didn't.
std::optional<CheckResult> no_answer(const ProcResult& r) {
  if (r.interrupted) return result_of(CheckStatus::Cancelled, "cancelled");
  if (r.timed_out) return result_of(CheckStatus::TimedOut, "timed out");
  if (!r.spawn_error.empty() || r.code == 127) return skipped("checker unavailable");
  return std::nullopt;
}

// ---- Kinds of file ----

bool is_header(const std::string& ext) {
  static const std::set<std::string> headers = {".h", ".hh", ".hpp", ".hxx", ".h++", ".inl", ".ipp"};
  return headers.count(ext) > 0;
}

bool is_c_family(const std::string& ext) {
  static const std::set<std::string> sources = {".c", ".cc", ".cpp", ".cxx", ".c++", ".m", ".mm"};
  return sources.count(ext) > 0 || is_header(ext);
}

bool read_text(const std::string& path, std::string& out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  out.clear();
  char buffer[8192];
  do {
    f.read(buffer, sizeof buffer);
    const size_t got = static_cast<size_t>(f.gcount());
    if (out.size() + got > kMaxFileBytes) return false;
    out.append(buffer, got);
  } while (f);
  return f.eof();
}

// ---- compile_commands.json ----

// Splits a compile_commands.json "command" string the way a shell would quote it.
class CommandSplitter {
 public:
  std::vector<std::string> split(const std::string& s) {
    for (size_t i = 0; i < s.size(); ++i) {
      const char c = s[i];
      if (c == '\\' && quote_ != '\'' && i + 1 < s.size()) add(s[++i]);
      else if (quote_) quoted(c);
      else unquoted(c);
    }
    finish();
    return std::move(words_);
  }

 private:
  void quoted(char c) {
    if (c == quote_) quote_ = 0;
    else add(c);
  }

  void unquoted(char c) {
    if (c == '\'' || c == '"') {
      quote_ = c;
      open_ = true;  // so that "" is still a word
    } else if (c == ' ' || c == '\t' || c == '\n') {
      finish();
    } else {
      add(c);
    }
  }

  void add(char c) {
    word_ += c;
    open_ = true;
  }

  void finish() {
    if (open_) words_.push_back(std::exchange(word_, {}));
    open_ = false;
  }

  std::vector<std::string> words_;
  std::string word_;
  bool open_ = false;  // there is a word, which may be empty
  char quote_ = 0;
};

// Where compile_commands.json may be: cwd, then its build-looking subdirectories in name order.
std::vector<std::string> database_paths(const std::string& cwd) {
  constexpr const char* kName = "compile_commands.json";
  std::vector<std::string> nested;
  std::error_code ec;
  for (fs::directory_iterator it(cwd, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
       it.increment(ec)) {
    const std::string name = it->path().filename().string();
    const bool build = name.starts_with("build") || name.starts_with("cmake-build-") || name == "out";
    if (it->is_directory(ec) && build) nested.push_back((it->path() / kName).string());
  }
  std::sort(nested.begin(), nested.end());
  nested.insert(nested.begin(), (fs::path(cwd) / kName).string());
  return nested;
}

std::vector<std::string> arguments_of(const json::Value& entry) {
  if (!entry["arguments"].is_array()) return CommandSplitter().split(entry["command"].as_str());
  std::vector<std::string> args;
  for (const json::Value& arg : entry["arguments"].items()) args.push_back(arg.as_str());
  return args;
}

SyntaxChecks::CompileEntry read_entry(const json::Value& e) {
  const std::string& directory = e["directory"].as_str();
  fs::path file(e["file"].as_str());
  if (file.is_relative()) file = fs::path(directory) / file;
  return {directory, file.lexically_normal().string(), arguments_of(e)};
}

// The entries in one database that say how to compile something.
std::vector<SyntaxChecks::CompileEntry> read_database(const std::string& path, const std::string& cwd) {
  std::vector<SyntaxChecks::CompileEntry> out;
  std::error_code ec;
  std::string text;
  json::Value db;
  if (!fs::exists(path, ec) || sensitive_file(path, cwd) || !read_text(path, text) || !json::try_parse(text, db) ||
      !db.is_array())
    return out;
  for (const json::Value& e : db.items())
    if (auto entry = read_entry(e); !entry.args.empty()) out.push_back(std::move(entry));
  return out;
}

// The entries of the first database that has any.
std::vector<SyntaxChecks::CompileEntry> load_database(const std::vector<std::string>& paths, const std::string& cwd) {
  for (const std::string& path : paths)
    if (auto entries = read_database(path, cwd); !entries.empty()) return entries;
  return {};
}

// ---- C and C++ ----

struct Flags {
  const SyntaxChecks::CompileEntry* entry;
  bool borrowed;  // another file's
};

// The entry for this file, or else a neighbour's, or any: headers and new files borrow flags.
Flags flags_for(const std::vector<SyntaxChecks::CompileEntry>& db, const std::string& path) {
  const auto own = std::ranges::find(db, path, &SyntaxChecks::CompileEntry::file);
  if (own != db.end()) return {&*own, false};
  const auto folder = [](const std::string& file) { return fs::path(file).parent_path().string(); };
  const std::string dir = folder(path);
  const auto near = std::ranges::find_if(db, [&](const auto& e) { return folder(e.file) == dir; });
  return {near == db.end() ? &db.front() : &*near, true};
}

// Never run the compiler path from the database, only a known compiler name from PATH.
std::string compiler_for(const SyntaxChecks::CompileEntry& entry, bool c_source) {
  static const std::set<std::string> known = {"c++", "g++", "clang++", "cc", "gcc", "clang"};
  const std::string name = fs::path(entry.args[0]).filename().string();
  if (known.count(name)) return name;
  return c_source ? "cc" : "c++";
}

std::vector<std::string> syntax_only(const SyntaxChecks::CompileEntry& entry, const std::string& path,
                                     const std::string& ext) {
  const bool c_source = lower_extension(entry.file) == ".c";
  std::vector<std::string> argv = {compiler_for(entry, c_source), "-fsyntax-only"};
  const std::vector<std::string> flags = safe_compile_flags(entry.args);
  argv.insert(argv.end(), flags.begin(), flags.end());
  argv.push_back("-fdiagnostics-color=never");
  if (is_header(ext)) argv.insert(argv.end(), {"-x", ext == ".h" && c_source ? "c-header" : "c++-header"});
  argv.push_back(path);
  return argv;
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

std::string caveat(const Flags& flags) {
  if (!flags.borrowed) return "";
  return "\n(flags borrowed from " + fs::path(flags.entry->file).filename().string() +
         "; this file has no compile_commands.json entry, so the result may be wrong)";
}

CheckResult check_c_family(SyntaxChecks& checks, const std::string& path, const std::string& ext, const std::string& cwd,
                           const std::atomic<bool>* cancel, long timeout_ms) {
  const auto& db = checks.compile_database(cwd);
  if (db.empty()) return skipped("no compile_commands.json entries");
  const Flags flags = flags_for(db, path);
  const std::vector<std::string> argv = syntax_only(*flags.entry, path, ext);
  const std::string& compiler = argv.front();
  const std::string& directory = flags.entry->directory;

  const auto started = std::chrono::steady_clock::now();
  const ProcResult r = run_process(argv, directory.empty() ? cwd : directory, timeout_ms, cancel);
  if (auto none = no_answer(r)) return *none;
  if (r.code == 0) return {CheckStatus::Passed, passed_note(compiler, started) + caveat(flags)};
  return {CheckStatus::Failed, failed_note(compiler, r.output) + caveat(flags)};
}

// ---- Other languages ----

CheckResult check_json(const std::string& path) {
  std::string text, error;
  if (!read_text(path, text)) return skipped("file cannot be read");
  json::Value v;
  if (json::try_parse(text, v, &error)) return result_of(CheckStatus::Passed, "valid JSON");
  return result_of(CheckStatus::Failed, "invalid JSON: " + clip_note(error, 300));
}

struct ToolCheck {
  const char* label;
  std::vector<std::string> argv;         // the file path is appended
  std::vector<std::string> extensions;
};

const ToolCheck* tool_check_for(const std::string& ext) {
  static const char* kPy =
      "import ast,sys\n"
      "p=sys.argv[1]\n"
      "try: ast.parse(open(p,'rb').read(),p)\n"
      "except SyntaxError as e:\n"
      "  print(f'{p}:{e.lineno}:{e.offset}: error: {e.msg}'); sys.exit(1)\n";
  static const ToolCheck checks[] = {
      {"python ast", {"python3", "-I", "-c", kPy}, {".py", ".pyi"}},
      {"bash -n", {"bash", "-n"}, {".sh", ".bash"}},
      {"node --check", {"node", "--check"}, {".js", ".mjs", ".cjs"}},
      {"gofmt -e", {"gofmt", "-e", "-l"}, {".go"}},
      {"ruby -c", {"ruby", "-c"}, {".rb"}},
      {"php -l", {"php", "-l"}, {".php"}},
  };
  for (const ToolCheck& check : checks)
    if (std::ranges::find(check.extensions, ext) != check.extensions.end()) return &check;
  return nullptr;
}

CheckResult run_tool_check(const ToolCheck& check, const std::string& path, const std::string& cwd,
                           const std::atomic<bool>* cancel, long timeout_ms) {
  std::vector<std::string> argv = check.argv;
  const std::string rel = fs::path(path).lexically_relative(cwd).string();
  argv.push_back(rel.empty() || rel.starts_with("..") ? path : "./" + rel);  // "./": never parsed as an option
  const ProcResult r = run_process(argv, cwd, timeout_ms, cancel);
  if (auto none = no_answer(r)) return *none;
  if (r.code == 0) return result_of(CheckStatus::Passed, std::string("syntax ok (") + check.label + ")");
  return result_of(CheckStatus::Failed, std::string(check.label) + " reports a syntax error:\n" + clip_note(r.output));
}

// Picks the checker for the file, unless it must not or need not run.
CheckResult run_check(SyntaxChecks& checks, const std::string& path, const std::string& cwd,
                      const std::atomic<bool>* cancel, long timeout_ms) {
  if (sensitive_file(path, cwd)) return skipped("sensitive or outside-workspace path");
  if (cancel && cancel->load()) return result_of(CheckStatus::Cancelled, "cancelled");
  const std::string ext = lower_extension(path);
  if (ext == ".json") return check_json(path);
  if (is_c_family(ext)) return check_c_family(checks, path, ext, cwd, cancel, timeout_ms);
  if (const ToolCheck* check = tool_check_for(ext)) return run_tool_check(*check, path, cwd, cancel, timeout_ms);
  return skipped("no parse-only checker for " + (ext.empty() ? std::string("files without an extension") : ext));
}

// ---- Flags that are safe to pass on ----

enum class Flag { Drop, Keep, DropWithValue, KeepWithValue };

Flag classify(const std::string& flag) {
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
  if (drop_pair.count(flag)) return Flag::DropWithValue;
  if (keep_pair.count(flag)) return Flag::KeepWithValue;
  const bool attached =
      std::any_of(std::begin(joined), std::end(joined), [&](const char* start) { return flag.starts_with(start); });
  return exact.count(flag) || attached ? Flag::Keep : Flag::Drop;
}

// A value that may follow a kept flag: an @file would be read for more arguments.
bool plain_value(const std::string& value) { return !value.empty() && value.front() != '@'; }

}  // namespace

std::vector<std::string> safe_compile_flags(const std::vector<std::string>& args) {
  std::vector<std::string> out;
  for (size_t i = 1; i < args.size(); ++i) {
    const std::string& arg = args[i];
    switch (classify(arg)) {
      case Flag::Drop: break;
      case Flag::Keep: out.push_back(arg); break;
      case Flag::DropWithValue: ++i; break;
      case Flag::KeepWithValue:
        if (++i < args.size() && plain_value(args[i])) out.insert(out.end(), {arg, args[i]});
        break;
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
