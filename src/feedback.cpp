#include "feedback.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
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
constexpr long kSnapshotTimeoutMs = 5000;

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
  std::string s = "[gx check] " + label + ": " + std::to_string(n_errors) + " error" + (n_errors == 1 ? "" : "s");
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
    std::snprintf(buf, sizeof buf, "[gx check] syntax ok (%s -fsyntax-only, %.1fs)", comp.c_str(), s);
    return buf + caveat;
  }
  std::string summary = summarize_diagnostics(r.output, comp + " -fsyntax-only");
  if (summary.empty()) summary = "[gx check] " + comp + " -fsyntax-only failed:\n" + clip_note(r.output);
  return summary + caveat;
}

// ------------------------------------------------------------ other languages

std::string check_json(const std::string& path) {
  std::string text;
  if (!read_text(path, text)) return "";
  std::string error;
  json::Value v;
  if (json::try_parse(text, v, &error)) return "[gx check] valid JSON";
  return "[gx check] invalid JSON: " + clip_note(error, 300);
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
  if (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) snap.files.emplace(std::move(rel), to_stamp(st));
}

}  // namespace

FileStamp stamp_of(const std::string& abs_path) {
  struct stat st {};
  if (stat(abs_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return {};
  return to_stamp(st);
}

Snapshot take_snapshot(const std::string& cwd) {
  Snapshot snap;
  auto failed = [](std::string why) {
    Snapshot none;
    none.problem = std::move(why);
    return none;
  };
  // Read the list as it arrives: in a large repository it is bigger than the capture limit.
  std::string partial;  // a path split between two chunks
  size_t count = 0;
  ProcResult r = run_process({"git", "-C", cwd, "ls-files", "-z", "-co", "--exclude-standard"}, cwd,
                             kSnapshotTimeoutMs, nullptr, git_safe_env(), [&](std::string_view chunk) {
                               for (;;) {
                                 size_t end = chunk.find('\0');
                                 partial.append(chunk.substr(0, end));
                                 if (end == std::string_view::npos) return true;
                                 if (++count > kMaxGitFiles) return false;
                                 add_to_snapshot(snap, cwd, std::move(partial));
                                 partial.clear();
                                 chunk.remove_prefix(end + 1);
                               }
                             });
  if (count > kMaxGitFiles) return failed("there are more than " + std::to_string(kMaxGitFiles) + " files");
  if (r.timed_out) return failed("listing the files took too long");
  if (r.spawn_error.empty() && r.code == 0) {
    snap.ok = snap.git = true;
    return snap;
  }
  snap.files.clear();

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
    if (snap.files.size() >= kMaxWalkFiles)
      return failed("there are more than " + std::to_string(kMaxWalkFiles) + " files and git can't list them");
    add_to_snapshot(snap, cwd, e.path().lexically_relative(cwd).string());
  }
  if (ec) return failed("the folder can't be read: " + ec.message());
  snap.ok = true;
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
  if (r.code == 0) return std::string("[gx check] syntax ok (") + tc.label + ")";
  return std::string("[gx check] ") + tc.label + " reports a syntax error:\n" + clip_note(r.output);
}

// ------------------------------------------------------------ Feedback

std::string Feedback::rel(const std::string& abs) const {
  std::string r = fs::path(abs).lexically_relative(cwd_).string();
  return r.empty() || r.rfind("..", 0) == 0 ? abs : r;
}

void Feedback::clear() {
  reads_.clear();
  pending_stale_.clear();
  not_shown_.clear();
  reported_problem_.clear();
  have_pre_ = reusable_ = reused_ = false;
}

void Feedback::forget_content() {
  not_shown_.clear();
  for (auto& [path, r] : reads_) {
    r.seen = false;
    r.lines.clear();
    r.total = r.cut_line = 0;
  }
}

void Feedback::forget_content(const std::string& abs_path) {
  not_shown_.clear();
  if (auto it = reads_.find(abs_path); it != reads_.end()) {
    it->second.seen = false;
    it->second.lines.clear();
    it->second.total = it->second.cut_line = 0;
  }
}

std::vector<std::string> Feedback::stale_reads() {
  std::vector<std::string> out;
  for (auto& [path, r] : reads_) {
    if (r.stale) continue;
    FileStamp now = stamp_of(path);
    if (now != r.stamp) {
      r = Read{now, true};
      out.push_back(path);
    }
  }
  return out;
}

std::string Feedback::refuse_write(const std::string& name, const json::Value& input) const {
  if (name != "write_file") return "";
  const std::string path = tool_path(ToolContext{cwd_, nullptr}, name, input);
  if (path.empty()) return "";
  const FileStamp now = stamp_of(path);
  if (now.size <= 0) return "";  // nothing there to lose
  auto it = reads_.find(path);
  if (it != reads_.end() && it->second.seen && it->second.stamp == now) return "";
  if (it != reads_.end() && it->second.stamp == now && !it->second.lines.empty()) {
    const Read& r = it->second;
    if (r.lines.size() == 1 && r.lines.begin()->first == 1 && r.lines.begin()->second == r.total)
      return "Not written: line " + std::to_string(r.cut_line) + " of " + rel(path) +
             " is too long for read_file to show in full, so you haven't seen all of it. Use edit_file.";
    std::string ranges;
    for (const auto& [first, last] : r.lines)
      ranges += (ranges.empty() ? "" : ", ") + std::to_string(first) + "-" + std::to_string(last);
    return "Not written: you have only read lines " + ranges + " of " + rel(path) + ", which has " +
           std::to_string(r.total) + ". Read the rest with read_file first, then write it, or use edit_file.";
  }
  const std::string why = it == reads_.end() || it->second.stamp == now
                              ? " already exists and you haven't read its current content."
                              : " changed since you last read it.";
  return "Not written: " + rel(path) + why + " Read it with read_file first, then write it, or use edit_file.";
}

void Feedback::before(const std::string& name, const json::Value& input, bool notes, bool back_to_back) {
  pending_stale_ = stale_reads();
  have_pre_ = false;
  // A stale read means something did change in between: report it as that, not as this command's change.
  reused_ = back_to_back && reusable_ && pending_stale_.empty();
  reusable_ = false;
  if (name == "read_file") {
    read_stamp_ = stamp_of(tool_path(ToolContext{cwd_, nullptr}, name, input));
  } else if (notes && ((name == "bash" && !is_read_only_command(input["command"].as_str())) ||
                       (name == "process" && (input["wait_ms"].as_num() > 0 || input["stop"].as_bool() ||
                                              !input["input"].as_str().empty())))) {
    if (!reused_) pre_ = take_snapshot(cwd_);
    have_pre_ = true;
  }
}

void Feedback::after(const std::string& name, const json::Value& input, ToolResult& result,
                     const std::atomic<bool>* cancel, bool with_notes) {
  std::vector<std::string> notes;
  const std::string path = tool_path(ToolContext{cwd_, nullptr}, name, input);
  repeated_ = false;

  if (name == "read_file" && !result.is_error) {
    Read& r = reads_[path];
    bool repeat = false;
    // Lines it read before, from a file that hasn't changed since, are still in the conversation: showing them
    // again would only add them to every later request. Asking for exactly the same again shows them, though.
    if (with_notes && r.stamp == read_stamp_ && !r.stale && result.total_lines > 0) {
      const long first = result.first_line, last = result.last_line;
      const bool covered = std::any_of(r.lines.begin(), r.lines.end(),
                                       [&](const auto& range) { return range.first <= first && range.second >= last; });
      const std::string key = path + ":" + std::to_string(first) + "-" + std::to_string(last);
      if (covered && key != not_shown_) {
        repeat = true;
        not_shown_ = key;
        result.text = "[gx] Not shown again: lines " + std::to_string(first) + "-" + std::to_string(last) + " of " + rel(path) +
                      " haven't changed since you read them earlier in this conversation, so they are above. If you "
                      "really need them again, make the same call once more.";
      }
    }
    repeated_ = repeat;
    if (!repeat) not_shown_.clear();
    if (!repeat && (r.stamp != read_stamp_ || r.stale)) r = Read{read_stamp_};
    if (!repeat && !r.seen && result.total_lines > 0) {
      long first = result.first_line, last = result.last_line;
      // Join the ranges this one overlaps or touches.
      for (auto it = r.lines.begin(); it != r.lines.end();) {
        if (it->first > last + 1 || it->second + 1 < first) {
          ++it;
          continue;
        }
        first = std::min(first, it->first);
        last = std::max(last, it->second);
        it = r.lines.erase(it);
      }
      r.lines[first] = last;
      r.total = result.total_lines;
      if (result.cut_line) r.cut_line = result.cut_line;
      r.seen = !r.cut_line && first == 1 && last == r.total;
    }
  } else if ((name == "write_file" || name == "edit_file") && !result.is_error) {
    bool was_stale = std::find(pending_stale_.begin(), pending_stale_.end(), path) != pending_stale_.end();
    if (was_stale && name == "edit_file")
      notes.push_back("[gx] " + rel(path) + " had changed outside your tools since you read it; the edit matched the current content.");
    // An edit shows the model only the part it matched.
    auto it = reads_.find(path);
    const bool seen = name == "write_file" || (it != reads_.end() && it->second.seen);
    reads_[path] = Read{stamp_of(path), false, seen};
    std::string check = with_notes ? check_file(path, cwd_, cancel) : "";
    if (!check.empty()) notes.push_back(std::move(check));
  } else if (have_pre_) {
    Snapshot post;
    if (pre_.ok) post = take_snapshot(cwd_);
    std::string problem = !pre_.ok ? pre_.problem : post.problem;
    if (problem.empty() && pre_.git != post.git) problem = "git's view of this folder changed while it ran";
    if (problem.empty()) {
      reported_problem_.clear();
    } else if (problem != reported_problem_) {
      notes.push_back("[gx] File changes were not tracked for this call: " + problem +
                      ". You won't be told again while this lasts, so check for changes yourself.");
      reported_problem_ = problem;
    }

    if (problem.empty()) {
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
              it->second = Read{stamp_of(abs), true, false};
            }
            items.push_back(std::move(item));
          }
        };
        add(cs.modified, "modified");
        add(cs.created, "new");  // created, or no longer ignored
        add(cs.deleted, "deleted");
        std::string note = "[gx] " + std::to_string(total) + " file" + (total == 1 ? "" : "s") +
                           " changed while this " + (name == "bash" ? "command" : "call") + " ran" +
                           (reused_ ? " or just before it" : "") + ": " + join(items, ", ");
        if (total > items.size()) note += ", and " + std::to_string(total - items.size()) + " more";
        notes.push_back(std::move(note));
      }
    }
    reusable_ = post.ok;
    if (reusable_) pre_ = std::move(post);
    have_pre_ = false;
  }

  std::vector<std::string> stale;
  for (const auto& p : pending_stale_)
    if (p != path) stale.push_back(rel(p));
  pending_stale_.clear();
  if (!stale.empty())
    notes.push_back("[gx] Changed outside your tools since you last read them: " + join(stale, ", ") +
                    ". Re-read before editing.");

  if (!with_notes || notes.empty()) return;
  append_note(result, join(notes, "\n"));
}

}  // namespace ax
