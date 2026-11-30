#include "feedback.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

namespace ax {

namespace {

constexpr size_t kMaxGitFiles = 100000;
constexpr size_t kMaxWalkFiles = 20000;
constexpr size_t kMaxListed = 20;     // paths named in a change report
constexpr size_t kMaxCheckErrors = 8;
constexpr long kCheckTimeoutMs = 10000;

std::string lower_ext(const std::string& path) {
  std::string e = fs::path(path).extension().string();
  std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return e;
}

bool read_text(const std::string& path, std::string& out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  out = std::move(ss).str();
  return true;
}

std::string join(const std::vector<std::string>& v, const char* sep) {
  std::string s;
  for (size_t i = 0; i < v.size(); ++i) s += (i ? sep : "") + v[i];
  return s;
}

std::string clip_note(std::string s, size_t max = 1500) {
  while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
  if (s.size() > max) s = s.substr(0, max) + " …";
  return s;
}

bool skipped_dir(const std::string& name) {
  if (name.empty() || name[0] == '.') return true;
  static const std::set<std::string> heavy = {"node_modules", "target", "dist", "out", "__pycache__",
                                              "venv", "vendor", "Pods", "DerivedData"};
  return heavy.count(name) || name.rfind("build", 0) == 0 || name.rfind("cmake-build-", 0) == 0;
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

struct CompileEntry {
  std::string directory, file;
  std::vector<std::string> args;
};

// compile_commands.json in cwd or a build-looking subdirectory of it.
std::vector<CompileEntry> load_compile_db(const std::string& cwd) {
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

  for (const auto& c : candidates) {
    std::string text;
    if (!fs::exists(c, ec) || !read_text(c, text)) continue;
    json::Value db;
    if (!json::try_parse(text, db) || !db.is_array()) continue;
    std::vector<CompileEntry> out;
    for (size_t i = 0; i < db.size(); ++i) {
      const json::Value& e = db.at(i);
      CompileEntry ce;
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
  return {};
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
  std::string s = "[ax check] " + label + ": " + std::to_string(n_errors) + " error" + (n_errors == 1 ? "" : "s");
  s += "\n" + join(errors, "\n");
  if (n_errors > errors.size()) s += "\n… " + std::to_string(n_errors - errors.size()) + " more";
  return s;
}

std::string check_c_family(const std::string& path, const std::string& ext, const std::string& cwd,
                           const std::atomic<bool>* cancel) {
  std::vector<CompileEntry> db = load_compile_db(cwd);
  if (db.empty()) return "";  // without real include paths a check is mostly false errors
  const CompileEntry* entry = nullptr;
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
  ProcResult r = run_process(argv, entry->directory.empty() ? cwd : entry->directory, kCheckTimeoutMs, cancel);
  if (!r.spawn_error.empty() || r.code == 127 || r.timed_out || r.interrupted) return "";
  if (r.code == 0) {
    double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    char buf[64];
    std::snprintf(buf, sizeof buf, "[ax check] syntax ok (%s -fsyntax-only, %.1fs)", comp.c_str(), s);
    return buf + caveat;
  }
  std::string summary = summarize_diagnostics(r.output, comp + " -fsyntax-only");
  if (summary.empty()) summary = "[ax check] " + comp + " -fsyntax-only failed:\n" + clip_note(r.output);
  return summary + caveat;
}

// ------------------------------------------------------------ other languages

std::string check_json(const std::string& path) {
  std::string text;
  if (!read_text(path, text)) return "";
  std::string error;
  json::Value v;
  if (json::try_parse(text, v, &error)) return "[ax check] valid JSON";
  return "[ax check] invalid JSON: " + clip_note(error, 300);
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

namespace {
FileStamp to_stamp(const struct stat& st) {
  FileStamp s;
  s.mode = static_cast<uint32_t>(st.st_mode);
#if defined(__APPLE__)
  s.mtime_ns = static_cast<int64_t>(st.st_mtimespec.tv_sec) * 1000000000 + st.st_mtimespec.tv_nsec;
#else
  s.mtime_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
#endif
  s.size = static_cast<int64_t>(st.st_size);
  return s;
}

// Adds one path to a snapshot. Symlinks are recorded themselves, not followed.
void add_to_snapshot(Snapshot& snap, const std::string& cwd, std::string rel) {
  struct stat st {};
  if (lstat((fs::path(cwd) / rel).c_str(), &st) != 0) return;
  if (S_ISDIR(st.st_mode)) snap.complete = false;  // submodule or nested repository: git lists only the folder
  else if (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) snap.files.emplace(std::move(rel), to_stamp(st));
}

size_t fingerprint(const Snapshot& snap) {
  size_t h = snap.git;
  auto mix = [&h](size_t v) { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); };
  for (const auto& [path, st] : snap.files) {
    mix(std::hash<std::string>{}(path));
    mix(std::hash<int64_t>{}(st.mtime_ns));
    mix(std::hash<int64_t>{}(st.size));
    mix(st.mode);
  }
  return h;
}

bool comparable(const Snapshot& s) { return s.ok && s.complete; }
}  // namespace

FileStamp stamp_of(const std::string& abs_path) {
  struct stat st {};
  if (stat(abs_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return {};
  return to_stamp(st);
}

Snapshot take_snapshot(const std::string& cwd) {
  Snapshot snap;
  snap.complete = true;
  ProcResult r = run_process({"git", "-C", cwd, "ls-files", "-z", "-co", "--exclude-standard"}, cwd, 5000, nullptr,
                             git_safe_env());
  if (r.spawn_error.empty() && r.code == 0 && !r.dropped) {
    size_t start = 0, count = 0;
    while (start < r.output.size()) {
      size_t end = r.output.find('\0', start);
      if (end == std::string::npos) end = r.output.size();
      if (end > start) {
        if (++count > kMaxGitFiles) return Snapshot{};
        add_to_snapshot(snap, cwd, r.output.substr(start, end - start));
      }
      start = end + 1;
    }
    snap.ok = snap.git = true;
    return snap;
  }

  // Not a git repository: bounded walk.
  std::error_code ec;
  fs::recursive_directory_iterator it(cwd, fs::directory_options::skip_permission_denied, ec), end;
  for (; !ec && it != end; it.increment(ec)) {
    const fs::directory_entry& e = *it;
    std::string name = e.path().filename().string();
    std::error_code ec2;
    if (e.symlink_status(ec2).type() == fs::file_type::directory) {
      if (skipped_dir(name)) it.disable_recursion_pending();
      continue;
    }
    if (name == ".DS_Store") continue;
    if (snap.files.size() >= kMaxWalkFiles) return Snapshot{};
    add_to_snapshot(snap, cwd, e.path().lexically_relative(cwd).string());
  }
  snap.ok = !ec;
  return snap;
}

ChangeSet diff_snapshots(const Snapshot& before, const Snapshot& after) {
  ChangeSet cs;
  for (const auto& [path, st] : after.files) {
    auto it = before.files.find(path);
    if (it == before.files.end()) cs.created.push_back(path);
    else if (it->second != st) cs.modified.push_back(path);
  }
  for (const auto& [path, st] : before.files)
    if (!after.files.count(path)) cs.deleted.push_back(path);
  return cs;
}

std::string check_file(const std::string& abs_path, const std::string& cwd, const std::atomic<bool>* cancel) {
  std::string ext = lower_ext(abs_path);
  if (ext == ".json") return check_json(abs_path);
  if (is_c_family(ext)) return check_c_family(abs_path, ext, cwd, cancel);
  ToolCheck tc;
  if (!tool_check_for(ext, tc)) return "";
  std::string rel = fs::path(abs_path).lexically_relative(cwd).string();
  tc.argv.push_back(rel.empty() || rel.rfind("..", 0) == 0 ? abs_path : "./" + rel);  // "./": never parsed as an option
  ProcResult r = run_process(tc.argv, cwd, kCheckTimeoutMs, cancel);
  if (!r.spawn_error.empty() || r.code == 127 || r.timed_out || r.interrupted) return "";
  if (r.code == 0) return std::string("[ax check] syntax ok (") + tc.label + ")";
  return std::string("[ax check] ") + tc.label + " reports a syntax error:\n" + clip_note(r.output);
}

// ------------------------------------------------------------ Feedback

std::string Feedback::rel(const std::string& abs) const {
  std::string r = fs::path(abs).lexically_relative(cwd_).string();
  return r.empty() || r.rfind("..", 0) == 0 ? abs : r;
}

void Feedback::clear() {
  reads_.clear();
  failures_.clear();
  pending_stale_.clear();
  have_pre_ = false;
}

std::vector<std::string> Feedback::stale_reads() {
  std::vector<std::string> out;
  for (auto& [path, r] : reads_) {
    if (r.stale) continue;
    FileStamp now = stamp_of(path);
    if (now != r.stamp) {
      r.stale = true;
      r.stamp = now;
      out.push_back(path);
    }
  }
  return out;
}

void Feedback::before(const std::string& name, const json::Value& input) {
  if (cwd_.empty()) cwd_ = fs::current_path().string();
  pending_stale_ = stale_reads();
  have_pre_ = false;
  const std::string cmd = name == "bash" ? input["command"].as_str() : "";
  if (name == "bash" && (!is_read_only_command(cmd) || failures_.count(cmd))) {
    pre_ = take_snapshot(cwd_);
    have_pre_ = pre_.ok;
  }
}

void Feedback::after(const std::string& name, const json::Value& input, ToolResult& result,
                     const std::atomic<bool>* cancel) {
  std::vector<std::string> notes;
  const std::string path = tool_path(ToolContext{cwd_, nullptr}, name, input);

  if (name == "read_file" && !result.is_error) {
    reads_[path] = Read{stamp_of(path), false};
  } else if ((name == "write_file" || name == "edit_file") && !result.is_error) {
    bool was_stale = std::find(pending_stale_.begin(), pending_stale_.end(), path) != pending_stale_.end();
    if (was_stale)
      notes.push_back(name == "write_file"
                          ? "[ax] " + rel(path) + " had changed outside your tools since you read it; this write replaced those changes."
                          : "[ax] " + rel(path) + " had changed outside your tools since you read it; the edit matched the current content.");
    reads_[path] = Read{stamp_of(path), false};
    std::string check = check_file(path, cwd_, cancel);
    if (!check.empty()) notes.push_back(std::move(check));
  } else if (name == "bash") {
    const std::string cmd = input["command"].as_str();
    const bool interrupted = result.text.find("[command interrupted by user]") != std::string::npos;
    const bool failed = result.is_error && !interrupted;
    const bool mutating = !is_read_only_command(cmd);
    Snapshot post;
    if ((mutating && have_pre_) || failed) post = take_snapshot(cwd_);

    if (mutating && have_pre_ && post.ok && pre_.git == post.git) {
      ChangeSet cs = diff_snapshots(pre_, post);
      // A path can also leave the list by becoming ignored; only report it if it is gone.
      cs.deleted.erase(std::remove_if(cs.deleted.begin(), cs.deleted.end(),
                                      [&](const std::string& p) {
                                        std::error_code ec;
                                        return fs::symlink_status(fs::path(cwd_) / p, ec).type() !=
                                               fs::file_type::not_found;
                                      }),
                       cs.deleted.end());
      if (!cs.empty()) {
        std::vector<std::string> items;
        size_t total = cs.created.size() + cs.modified.size() + cs.deleted.size();
        auto add = [&](const std::vector<std::string>& v, const char* verb) {
          for (const auto& p : v) {
            if (items.size() >= kMaxListed) return;
            std::string abs = (fs::path(cwd_) / p).lexically_normal().string();
            std::string item = std::string(verb) + " " + p;
            if (auto it = reads_.find(abs); it != reads_.end()) {
              item += " (you read this earlier; re-read before editing)";
              it->second = Read{stamp_of(abs), true};
            }
            items.push_back(std::move(item));
          }
        };
        add(cs.modified, "modified");
        add(cs.created, "new");  // created, or no longer ignored
        add(cs.deleted, "deleted");
        std::string note = "[ax] " + std::to_string(total) + " file" + (total == 1 ? "" : "s") +
                           " changed while this command ran: " + join(items, ", ");
        if (total > items.size()) note += ", and " + std::to_string(total - items.size()) + " more";
        notes.push_back(std::move(note));
      }
    }

    // F3: same failure, same output. Compares the workspace right after the last
    // failure with the workspace just before this attempt.
    if (failed) {
      Failure now{comparable(post), fingerprint(post), std::hash<std::string>{}(result.text), 0};
      auto it = failures_.find(cmd);
      if (it != failures_.end() && it->second.output_hash == now.output_hash) {
        const bool known = it->second.comparable && have_pre_ && comparable(pre_);
        if (!known || it->second.fingerprint == fingerprint(pre_)) {
          now.repeats = it->second.repeats + 1;
          std::string note = "[ax] Identical failure: this exact command failed with the same output last time (repeat " +
                             std::to_string(now.repeats) + ")";
          if (known)
            note += pre_.git ? "; no changes detected in tracked or unignored files between attempts"
                             : "; no changes detected between attempts in the files ax scans (hidden, build and "
                               "dependency folders are skipped)";
          notes.push_back(note + ".");
        }
      }
      failures_[cmd] = now;
    } else if (!result.is_error) {
      failures_.erase(cmd);
    }
    have_pre_ = false;
  }

  std::vector<std::string> stale;
  for (const auto& p : pending_stale_)
    if (p != path) stale.push_back(rel(p));
  pending_stale_.clear();
  if (!stale.empty())
    notes.push_back("[ax] Changed outside your tools since you last read them: " + join(stale, ", ") +
                    ". Re-read before editing.");

  if (notes.empty()) return;
  std::string extra = join(notes, "\n");
  if (result.content.is_array() && result.content.size() > 0) {
    result.content.push(json::Value(json::Object{{"type", "text"}, {"text", extra}}));
  } else {
    result.text += "\n\n" + extra;
  }
}

}  // namespace ax
