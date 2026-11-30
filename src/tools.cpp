#include "tools.hpp"

#include "rpc.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cctype>
#include <chrono>
#include <cstring>
#include <map>
#include <set>
#include <vector>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace ax {

namespace {

using json::Array;
using json::Object;
using json::Value;

constexpr size_t kMaxToolOutput = 30000;     // chars returned to the model
constexpr size_t kMaxCapture = 4 << 20;      // bytes buffered from a command
constexpr size_t kMaxReadBytes = 16 << 20;   // largest file read_file will load
constexpr int kDefaultReadLines = 2000;
constexpr size_t kMaxLineLen = 2000;

Value prop(const char* type, const char* desc) {
  return Value(Object{{"type", type}, {"description", desc}});
}

Value tool(const char* name, const char* desc, Object props, Array required) {
  return Value(Object{
      {"name", name},
      {"description", desc},
      // Large inputs (file bodies) stream as generated; we validate ourselves.
      {"eager_input_streaming", true},
      {"input_schema", Value(Object{{"type", "object"},
                                    {"properties", Value(std::move(props))},
                                    {"required", Value(std::move(required))}})},
  });
}

ToolResult err(std::string msg) { return {std::move(msg), true}; }

// Head + tail truncation so the model sees both the start and the end.
std::string clip(const std::string& s, size_t limit = kMaxToolOutput) {
  if (s.size() <= limit) return s;
  size_t half = limit / 2;
  return s.substr(0, half) + "\n\n... [" + std::to_string(s.size() - 2 * half) +
         " characters truncated] ...\n\n" + s.substr(s.size() - half);
}

bool get_str(const Value& in, const char* key, std::string& out, ToolResult& e, bool required = true) {
  const Value* v = in.find(key);
  if (!v || v->is_null()) {
    if (required) e = err(std::string("missing required parameter: ") + key);
    return !required;
  }
  if (!v->is_string()) {
    e = err(std::string("parameter '") + key + "' must be a string");
    return false;
  }
  out = v->as_str();
  return true;
}

fs::path resolve(const ToolContext& ctx, const std::string& p) {
  fs::path path(p);
  if (!p.empty() && p[0] == '~') {
    if (const char* home = std::getenv("HOME")) path = fs::path(home) / p.substr(p.size() > 1 ? 2 : 1);
  }
  if (path.is_absolute()) return path.lexically_normal();
  return (fs::path(ctx.cwd.empty() ? fs::current_path().string() : ctx.cwd) / path).lexically_normal();
}

bool read_all(const fs::path& p, std::string& out, std::string& error) {
  std::error_code ec;
  if (!fs::exists(p, ec)) { error = "file not found: " + p.string(); return false; }
  if (fs::is_directory(p, ec)) { error = p.string() + " is a directory (use bash ls)"; return false; }
  auto size = fs::file_size(p, ec);
  if (!ec && size > kMaxReadBytes) { error = "file too large (" + std::to_string(size) + " bytes)"; return false; }
  std::ifstream f(p, std::ios::binary);
  if (!f) { error = "cannot open " + p.string(); return false; }
  std::ostringstream ss;
  ss << f.rdbuf();
  out = std::move(ss).str();
  return true;
}

bool write_all(const fs::path& p, const std::string& data, std::string& error) {
  std::error_code ec;
  if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
  std::ofstream f(p, std::ios::binary | std::ios::trunc);
  if (!f) { error = "cannot write " + p.string(); return false; }
  f.write(data.data(), static_cast<std::streamsize>(data.size()));
  if (!f) { error = "write failed for " + p.string(); return false; }
  return true;
}

}  // namespace

ProcResult run_process(const std::vector<std::string>& argv, const std::string& cwd, long timeout_ms,
                       const std::atomic<bool>* cancel_flag, const EnvList& env) {
  static const std::atomic<bool> never{false};
  const std::atomic<bool>& cancel = cancel_flag ? *cancel_flag : never;
  ProcResult res;
  int fds[2];
  if (!make_pipe(fds)) {
    res.spawn_error = "pipe() failed";
    return res;
  }
  int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
  SpawnSpec spec;
  spec.argv = argv;
  spec.env = env;
  spec.cwd = cwd;
  spec.stdin_fd = devnull;
  spec.stdout_fd = fds[1];
  spec.stderr_fd = fds[1];
  pid_t pid = spawn_child(spec, res.spawn_error);  // own process group: we kill the whole tree
  if (devnull >= 0) close(devnull);
  close(fds[1]);
  if (pid < 0) {
    close(fds[0]);
    if (res.spawn_error.empty()) res.spawn_error = "spawn failed";
    return res;
  }
  fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);

  std::string& out = res.output;
  auto start = std::chrono::steady_clock::now();
  bool exited = false;
  int status = 0;
  char buf[16384];

  auto drain = [&] {
    for (;;) {
      ssize_t r = read(fds[0], buf, sizeof buf);
      if (r <= 0) return r;
      size_t room = out.size() < kMaxCapture ? kMaxCapture - out.size() : 0;
      size_t take = static_cast<size_t>(r) < room ? static_cast<size_t>(r) : room;
      out.append(buf, take);
      res.dropped += static_cast<size_t>(r) - take;
    }
  };

  for (;;) {
    pollfd pfd{fds[0], POLLIN, 0};
    poll(&pfd, 1, 50);
    ssize_t r = drain();
    if (r == 0) break;  // EOF: every writer closed
    if (!exited && waitpid(pid, &status, WNOHANG) == pid) {
      // Child exited; background jobs may still hold the pipe, so drain what
      // is buffered and stop instead of waiting for EOF.
      exited = true;
      poll(&pfd, 1, 20);
      drain();
      break;
    }
    if (cancel.load()) { res.interrupted = true; break; }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    if (ms > timeout_ms) { res.timed_out = true; break; }
  }
  close(fds[0]);
  if (!exited) {
    if (res.timed_out || res.interrupted) kill(-pid, SIGKILL);
    // Output closed but the child may still run; keep honoring timeout/cancel.
    while (waitpid(pid, &status, WNOHANG) != pid) {
      auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
      if (!res.timed_out && ms > timeout_ms) res.timed_out = true;
      if (!res.interrupted && cancel.load()) res.interrupted = true;
      if (res.timed_out || res.interrupted) kill(-pid, SIGKILL);
      usleep(20000);
    }
  }
  res.code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
  return res;
}

namespace {

// ---------------------------------------------------------------- tools

ToolResult read_file(const Value& in, const ToolContext& ctx) {
  ToolResult e;
  std::string path;
  if (!get_str(in, "path", path, e)) return e;
  long offset = static_cast<long>(in["offset"].as_num(1));
  long limit = static_cast<long>(in["limit"].as_num(kDefaultReadLines));
  if (offset < 1) offset = 1;
  if (limit < 1) limit = kDefaultReadLines;

  std::string data, error;
  if (!read_all(resolve(ctx, path), data, error)) return err(error);
  if (std::string_view(data).substr(0, 8192).find('\0') != std::string_view::npos)
    return err("binary file, not shown: " + path);
  if (data.empty()) return {"(empty file)", false};

  std::string out;
  long lineno = 0, shown = 0;
  size_t pos = 0;
  char num[16];
  while (pos <= data.size()) {
    size_t nl = data.find('\n', pos);
    size_t end = nl == std::string::npos ? data.size() : nl;
    if (nl == std::string::npos && pos == data.size()) break;  // trailing newline
    ++lineno;
    if (lineno >= offset && shown < limit) {
      std::string_view line(data.data() + pos, end - pos);
      std::snprintf(num, sizeof num, "%6ld\t", lineno);
      out += num;
      if (line.size() > kMaxLineLen) {
        out.append(line.substr(0, kMaxLineLen));
        out += " [line truncated]";
      } else {
        out.append(line);
      }
      out.push_back('\n');
      ++shown;
    }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  if (lineno >= offset + shown)
    out += "[" + std::to_string(lineno) + " lines total; showing " + std::to_string(offset) + "-" +
           std::to_string(offset + shown - 1) + ". Use offset/limit to read more.]\n";
  return {clip(out, 120000), false};
}

ToolResult write_file(const Value& in, const ToolContext& ctx) {
  ToolResult e;
  std::string path, content;
  if (!get_str(in, "path", path, e) || !get_str(in, "content", content, e)) return e;
  std::string error;
  if (!write_all(resolve(ctx, path), content, error)) return err(error);
  return {"Wrote " + std::to_string(content.size()) + " bytes to " + path, false};
}

ToolResult edit_file(const Value& in, const ToolContext& ctx) {
  ToolResult e;
  std::string path, old_s, new_s;
  if (!get_str(in, "path", path, e) || !get_str(in, "old_string", old_s, e) ||
      !get_str(in, "new_string", new_s, e))
    return e;
  bool all = in["replace_all"].as_bool(false);
  if (old_s.empty()) return err("old_string is empty; use write_file to create a file");
  if (old_s == new_s) return err("old_string and new_string are identical");

  fs::path p = resolve(ctx, path);
  std::string data, error;
  if (!read_all(p, data, error)) return err(error);

  size_t count = 0;
  for (size_t pos = data.find(old_s); pos != std::string::npos; pos = data.find(old_s, pos + old_s.size()))
    ++count;
  if (count == 0)
    return err("old_string not found in " + path +
               ". It must match exactly, including whitespace. Re-read the file and retry.");
  if (count > 1 && !all)
    return err("old_string appears " + std::to_string(count) + " times in " + path +
               ". Add surrounding context to make it unique, or set replace_all.");

  std::string out;
  out.reserve(data.size() + count * (new_s.size() > old_s.size() ? new_s.size() - old_s.size() : 0));
  size_t last = 0;
  for (size_t pos = data.find(old_s); pos != std::string::npos; pos = data.find(old_s, last)) {
    out.append(data, last, pos - last);
    out += new_s;
    last = pos + old_s.size();
    if (!all) break;
  }
  out.append(data, last, std::string::npos);
  if (!write_all(p, out, error)) return err(error);
  return {"Edited " + path + " (" + std::to_string(all ? count : 1) + " replacement" +
              ((all ? count : 1) == 1 ? "" : "s") + ")",
          false};
}

ToolResult bash(const Value& in, const ToolContext& ctx) {
  ToolResult e;
  std::string cmd;
  if (!get_str(in, "command", cmd, e)) return e;
  long timeout_ms = static_cast<long>(in["timeout_ms"].as_num(120000));
  if (timeout_ms <= 0) timeout_ms = 120000;
  if (timeout_ms > 600000) timeout_ms = 600000;

  ProcResult r = run_process({access("/bin/bash", X_OK) == 0 ? "/bin/bash" : "/bin/sh", "-c", cmd}, ctx.cwd,
                             timeout_ms, ctx.cancel, is_read_only_command(cmd) ? git_safe_env() : EnvList{});
  if (!r.spawn_error.empty()) return err(r.spawn_error);
  std::string out = std::move(r.output);
  if (r.dropped) out += "\n[" + std::to_string(r.dropped) + " more bytes not captured]";
  std::string text = clip(out);
  if (text.empty()) text = "(no output)";
  if (r.timed_out) return err(text + "\n[command timed out after " + std::to_string(timeout_ms) + " ms]");
  if (r.interrupted) return err(text + "\n[command interrupted by user]");
  if (r.code != 0) return {text + "\n[exit code: " + std::to_string(r.code) + "]", true};
  return {text, false};
}

std::string first_line(const std::string& s, size_t max = 100) {
  std::string l = s.substr(0, s.find('\n'));
  if (l.size() > max) l = l.substr(0, max) + "…";
  else if (l.size() < s.size()) l += " …";
  return l;
}

}  // namespace

json::Value tool_definitions() {
  return Value(Array{
      tool("read_file",
           "Read a text file. Output lines are prefixed with their 1-based line number and a tab "
           "(the prefix is not part of the file). Reads up to 2000 lines; use offset and limit for "
           "larger files.",
           Object{{"path", prop("string", "File path, absolute or relative to the working directory")},
                  {"offset", prop("integer", "1-based line to start reading from")},
                  {"limit", prop("integer", "Maximum number of lines to return")}},
           Array{"path"}),
      tool("write_file",
           "Create or overwrite a file with the given content. Parent directories are created. "
           "Prefer edit_file for changes to existing files.",
           Object{{"path", prop("string", "File path")},
                  {"content", prop("string", "The full file content")}},
           Array{"path", "content"}),
      tool("edit_file",
           "Replace an exact string in a file. old_string must match the file exactly, including "
           "whitespace and indentation, and must be unique unless replace_all is true. Read the file "
           "first. Do not include line-number prefixes from read_file.",
           Object{{"path", prop("string", "File path")},
                  {"old_string", prop("string", "Exact text to replace")},
                  {"new_string", prop("string", "Replacement text")},
                  {"replace_all", prop("boolean", "Replace every occurrence (default false)")}},
           Array{"path", "old_string", "new_string"}),
      tool("bash",
           "Run a shell command with bash in the working directory and return stdout and stderr. "
           "No stdin and no TTY: do not run interactive commands. Use it for search (rg, grep, find), "
           "builds, tests and git. Output over 30000 characters is truncated in the middle.",
           Object{{"command", prop("string", "The command to run")},
                  {"timeout_ms", prop("integer", "Timeout in milliseconds (default 120000, max 600000)")}},
           Array{"command"}),
  });
}

bool is_builtin_tool(const std::string& name) {
  return name == "read_file" || name == "write_file" || name == "edit_file" || name == "bash";
}

bool tool_needs_approval(const std::string& name) { return name != "read_file"; }

namespace {

std::vector<std::string> split_words(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  bool in_word = false;  // '' is a word even though it is empty
  char quote = 0;
  for (char c : s) {
    if (quote) {
      if (c == quote) quote = 0;
      else cur.push_back(c);
    } else if (c == '\'' || c == '"') {
      quote = c;
      in_word = true;
    } else if (c == ' ' || c == '\t') {
      if (in_word) out.push_back(std::move(cur)), cur.clear();
      in_word = false;
    } else {
      cur.push_back(c);
      in_word = true;
    }
  }
  if (in_word) out.push_back(std::move(cur));
  return out;
}

// No chaining, redirection, substitution, backgrounding or newlines outside
// single quotes (double quotes still expand $(...) and backticks). When
// `segments` is given, splits the command on unquoted pipes.
bool is_simple(const std::string& cmd, bool allow_pipes, std::vector<std::string>* segments = nullptr) {
  char quote = 0;
  std::string cur;
  for (size_t i = 0; i < cmd.size(); ++i) {
    char c = cmd[i];
    if (c == '\n' || c == '\r' || c == '\0') return false;
    if (quote == '\'') {
      if (c == '\'') quote = 0;
      cur.push_back(c);
      continue;
    }
    if (c == '\\') return false;  // escapes make the parse ambiguous; ask instead
    if (c == '`') return false;
    if (c == '$' && i + 1 < cmd.size() && (cmd[i + 1] == '(' || cmd[i + 1] == '{')) return false;
    if (quote == '"') {
      if (c == '"') quote = 0;
      cur.push_back(c);
      continue;
    }
    if (c == '\'' || c == '"') {
      quote = c;
      cur.push_back(c);
      continue;
    }
    if (c == ';' || c == '&' || c == '>' || c == '<') return false;
    if (c == '|') {
      if (!allow_pipes) return false;
      if (segments) segments->push_back(std::move(cur));
      cur.clear();
      continue;
    }
    cur.push_back(c);
  }
  if (quote) return false;
  if (segments) segments->push_back(std::move(cur));
  return true;
}

// The options a program may be given without approval. Anything else asks, so
// an option we don't know about can never run a program or write a file.
struct SafeOptions {
  // Letters allowed after a single dash. Every letter of the word must be here,
  // including any attached value: whether -xy means "-x -y" or "-x with value y"
  // varies by platform, and this is safe either way.
  std::string letters;
  std::set<std::string> words;  // allowed exactly (before any '='), e.g. "--files" or find's "-name"
  bool any = false;             // no option of this program is risky
};

const SafeOptions* safe_options(const std::string& prog) {
  // Left out on purpose: sort -o/-T/--compress-program, tree -o/-R/-H, file -C/-z,
  // diff -l (runs pr), rg --pre/--hostname-bin/-z, fd -x/-X/-l, printf -v.
  static const std::map<std::string, SafeOptions> table = [] {
    std::map<std::string, SafeOptions> t;
    for (const char* prog : {"ls", "pwd", "echo", "true", "type", "uname", "whoami", "id", "ps", "sw_vers"})
      t[prog].any = true;
    t["printf"] = {};
    t["hostname"] = {"fs", {}};
    t["date"] = {"uIR", {}};
    t["cat"] = {"nbetvsuAET", {}};
    t["head"] = {"ncqv", {"--lines", "--bytes"}};
    t["tail"] = {"ncqvrfF", {"--lines", "--bytes"}};
    t["wc"] = {"lwcmL", {}};
    t["nl"] = {"abdfhilnpstvw", {}};
    t["cut"] = {"bcdfns", {}};
    t["tr"] = {"cCdsu", {}};
    t["uniq"] = {"cdfisu", {}};
    t["sort"] = {"bcdfghikMnrRstuVz", {"--reverse", "--numeric-sort", "--human-numeric-sort", "--unique", "--key",
                                       "--field-separator", "--version-sort"}};
    t["column"] = {"tsnc", {}};
    t["basename"] = {"asz", {}};
    t["dirname"] = {"z", {}};
    t["realpath"] = {"emqsz", {}};
    t["readlink"] = {"efmn", {}};
    t["which"] = {"as", {}};
    t["whereis"] = {"bms", {}};
    t["stat"] = {"cfFlLnrstx", {"--format", "--printf"}};
    t["du"] = {"acdghHkLmPsx", {"--max-depth", "--summarize", "--human-readable"}};
    t["df"] = {"ahiklmPtT", {}};
    t["file"] = {"bhiIL", {"--brief", "--mime", "--mime-type"}};
    t["tree"] = {"aCdDfghiILnpPsu", {"--dirsfirst", "--gitignore", "--noreport", "--du", "--prune", "--filelimit"}};
    t["cmp"] = {"bilns", {}};
    t["diff"] = {"abBcCiNqrstuUwy", {"--brief", "--recursive", "--unified", "--color", "--ignore-all-space"}};
    t["md5"] = {"qr", {}};
    t["md5sum"] = t["sha256sum"] = {"bct", {}};
    t["jq"] = {"acCejMnrsS", {"--raw-output", "--compact-output", "--slurp", "--null-input", "--exit-status",
                              "--sort-keys", "--tab", "--arg", "--argjson"}};
    t["grep"] = t["egrep"] = t["fgrep"] = {
        "aABcCeEFGhHiIlLmnoPqrRsvwxy",
        {"--include", "--exclude", "--exclude-dir", "--color", "--colour", "--line-number", "--ignore-case",
         "--recursive", "--count", "--files-with-matches", "--files-without-match", "--only-matching",
         "--extended-regexp", "--fixed-strings", "--perl-regexp", "--word-regexp", "--invert-match", "--max-count",
         "--context", "--after-context", "--before-context", "--no-filename", "--with-filename", "--regexp"}};
    t["rg"] = {
        "aABcCeFgHiIlLmMnNopPqrsStTuUvwx",
        {"--files", "--hidden", "--no-ignore", "--no-ignore-vcs", "--glob", "--iglob", "--type", "--type-not",
         "--type-list", "--line-number", "--no-line-number", "--ignore-case", "--smart-case", "--case-sensitive",
         "--word-regexp", "--invert-match", "--count", "--count-matches", "--files-with-matches",
         "--files-without-match", "--only-matching", "--fixed-strings", "--regexp", "--context", "--after-context",
         "--before-context", "--heading", "--no-heading", "--with-filename", "--no-filename", "--max-count",
         "--max-depth", "--max-columns", "--multiline", "--pcre2", "--json", "--sort", "--stats", "--color",
         "--column", "--vimgrep", "--trim", "--null", "--no-messages", "--replace"}};
    t["fd"] = {"adeEgHiILpst",
               {"--hidden", "--no-ignore", "--glob", "--extension", "--exclude", "--type", "--max-depth",
                "--absolute-path", "--full-path", "--fixed-strings", "--ignore-case", "--case-sensitive"}};
    t["find"] = {"",
                 {"-name", "-iname", "-path", "-ipath", "-wholename", "-iwholename", "-regex", "-iregex", "-type",
                  "-maxdepth", "-mindepth", "-size", "-mtime", "-mmin", "-newer", "-empty", "-perm", "-user",
                  "-group", "-links", "-not", "-and", "-or", "-a", "-o", "-true", "-false", "-print", "-print0",
                  "-ls", "-prune", "-quit", "-depth", "-xdev", "-mount", "-follow", "-readable", "-writable",
                  "-executable", "-H", "-L", "-P", "-E"}};
    // Shared by the read-only subcommands. Not here: -o, --output, -O,
    // --open-files-in-pager, --ext-diff.
    t["git"] = {
        "abBcCdDeEFghHiIlLmMnpPqrsStuUvwWxzAG",
        {"--no-pager", "--stat", "--shortstat", "--numstat", "--name-only", "--name-status", "--summary", "--cached",
         "--staged", "--patch", "--no-patch", "--unified", "--color", "--no-color", "--word-diff", "--color-words",
         "--ignore-all-space", "--ignore-space-change", "--ignore-blank-lines", "--diff-filter", "--find-renames",
         "--merge-base", "--exit-code", "--quiet", "--check", "--oneline", "--graph", "--decorate", "--no-decorate",
         "--all", "--branches", "--remotes", "--tags", "--format", "--pretty", "--date", "--abbrev-commit",
         "--abbrev", "--since", "--until", "--after", "--before", "--author", "--committer", "--grep", "--follow",
         "--first-parent", "--merges", "--no-merges", "--reverse", "--max-count", "--skip", "--not", "--short",
         "--branch", "--show-stash", "--porcelain", "--long", "--ignored", "--untracked-files", "--others",
         "--modified", "--deleted", "--stage", "--exclude-standard", "--full-name", "--line-number",
         "--ignore-case", "--word-regexp", "--count", "--files-with-matches", "--extended-regexp",
         "--fixed-strings", "--perl-regexp", "--show-toplevel", "--show-prefix", "--abbrev-ref", "--git-dir",
         "--is-inside-work-tree", "--verify", "--symbolic-full-name", "--always", "--dirty", "--match", "--name-status",
         "--line-porcelain", "--numbered", "--email", "--list", "--show-current"}};
    return t;
  }();
  auto it = table.find(prog);
  return it == table.end() ? nullptr : &it->second;
}

bool option_allowed(const SafeOptions& safe, const std::string& word) {
  if (safe.any || word.size() < 2 || word[0] != '-' || word == "--") return true;
  if (safe.words.count(word.substr(0, word.find('=')))) return true;
  if (word[1] == '-') return false;
  for (size_t i = 1; i < word.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(word[i]);
    if (c >= 0x80) return false;
    if (std::isalpha(c) && safe.letters.find(static_cast<char>(c)) == std::string::npos) return false;
  }
  return true;  // only allowed letters, plus digits and punctuation such as -20, -t: or -f1,2
}

bool read_only_segment(const std::vector<std::string>& w) {
  if (w.empty()) return false;
  std::string prog = w[0];
  if (size_t slash = prog.rfind('/'); slash != std::string::npos) {
    std::string dir = prog.substr(0, slash);
    if (dir != "/bin" && dir != "/usr/bin") return false;  // ./ls is the workspace's program, not ls
    prog = prog.substr(slash + 1);
  }
  const SafeOptions* safe = safe_options(prog);
  if (!safe) return false;
  // Words after "--" are checked too: it may really be the value of an option before it.
  for (size_t i = 1; i < w.size(); ++i) {
    // find's -10k and -7 are values: none of its actions start with a digit.
    bool find_number = prog == "find" && w[i].size() > 1 && w[i][0] == '-' &&
                       std::isdigit(static_cast<unsigned char>(w[i][1]));
    if (!find_number && !option_allowed(*safe, w[i])) return false;
  }

  // Programs whose plain arguments can write or change something.
  if (prog == "uniq") {  // a second file is the output, even one named like an option
    for (size_t i = 1; i < w.size(); ++i)
      if ((w[i] == "--" || w[i] == "-" || w[i][0] != '-') && i + 1 != w.size()) return false;
  }
  if (prog == "hostname" || prog == "date") {  // a plain argument sets the name or the clock
    for (size_t i = 1; i < w.size(); ++i)
      if (w[i].empty() || (w[i][0] != '-' && !(prog == "date" && w[i][0] == '+'))) return false;
  }
  if (prog == "git") {
    size_t i = 1;
    while (i < w.size() && w[i] == "--no-pager") ++i;
    if (i >= w.size()) return false;
    const std::string& sub = w[i];
    static const std::set<std::string> git_ro = {"status", "diff", "log", "show", "blame", "ls-files", "rev-parse",
                                                 "describe", "shortlog", "grep", "ls-tree", "cat-file"};
    if (git_ro.count(sub)) return true;
    // Listing forms only.
    auto only = [&](std::initializer_list<const char*> ok) {
      for (size_t j = i + 1; j < w.size(); ++j) {
        bool fine = false;
        for (const char* o : ok) fine = fine || w[j] == o;
        if (!fine) return false;
      }
      return true;
    };
    if (sub == "branch") return only({"-a", "-r", "-v", "-vv", "--list", "--show-current", "--all"});
    if (sub == "remote") return only({"-v"});
    if (sub == "tag") return only({"-l", "--list"});
    if (sub == "stash") return i + 2 == w.size() && w[i + 1] == "list";
    return false;
  }
  return true;
}

// True when bash could turn part of the command into words this parser never
// sees. `globs` is set if there is any unquoted glob.
bool has_hidden_words(const std::string& cmd, bool& globs) {
  globs = false;
  char quote = 0;
  char word_start = 0;  // first raw character of the current word
  for (size_t i = 0; i < cmd.size(); ++i) {
    char c = cmd[i];
    if (quote == '\'') {
      if (c == quote) quote = 0;
      continue;
    }
    if (quote == '"') {
      if (c == quote) quote = 0;
      // "foo$" is literal, but "$VAR" could become an option and "$[..]" is evaluated.
      else if (c == '$' && (i + 1 >= cmd.size() || !std::strchr("\" |)/", cmd[i + 1]))) return true;
      continue;
    }
    if (c == ' ' || c == '\t' || c == '|') {
      word_start = 0;
      continue;
    }
    // In some locales bash splits words on other blank bytes, such as 0xA0.
    if (static_cast<unsigned char>(c) >= 0x80 || static_cast<unsigned char>(c) < 0x20) return true;
    if (!word_start) word_start = c;
    if (std::strchr("${()", c)) return true;  // $VAR, $'..', {a,b}, functions and subshells
    if (c == '\'' || c == '"') {
      quote = c;
    } else if (c == '*' || c == '?' || c == '[') {
      globs = true;
      // The workspace chooses its file names: `*` can expand to --pre=x, but src/*.cpp can't.
      if (!std::isalnum(static_cast<unsigned char>(word_start)) && !std::strchr("._/", word_start)) return true;
    }
  }
  return false;
}

bool uses_git(const std::vector<std::string>& segments) {
  for (const auto& seg : segments) {
    std::vector<std::string> w = split_words(seg);
    if (!w.empty() && fs::path(w[0]).filename() == "git") return true;
  }
  return false;
}

// Repository config keys that cannot make a read-only git command run a program.
// Anything else needs approval. fsmonitor and hooksPath are overridden by git_safe_env().
bool harmless_git_key(const std::string& key) {
  static const std::set<std::string> exact = {
      "core.repositoryformatversion", "core.filemode", "core.bare", "core.logallrefupdates", "core.ignorecase",
      "core.precomposeunicode", "core.symlinks", "core.autocrlf", "core.eol", "core.safecrlf", "core.longpaths",
      "core.hookspath", "core.fsmonitor", "core.untrackedcache", "core.sparsecheckout", "core.sparsecheckoutcone",
      "extensions.objectformat", "extensions.worktreeconfig", "extensions.refstorage", "user.name", "user.email",
      "user.signingkey", "commit.gpgsign", "pull.rebase", "pull.ff", "push.default", "push.autosetupremote",
      "fetch.prune", "init.defaultbranch", "lfs.repositoryformatversion"};
  if (exact.count(key)) return true;
  size_t first = key.find('.'), last = key.rfind('.');
  if (first == std::string::npos || first == last) return false;
  std::string section = key.substr(0, first), name = key.substr(last + 1);
  if (section == "branch") return true;
  static const std::set<std::string> remote = {"url", "pushurl", "fetch", "tagopt", "prune", "gh-resolved"};
  return section == "remote" && remote.count(name) > 0;
}

bool git_repo_is_harmless(const std::string& cwd) {
  const EnvList env = git_safe_env();
  // Listing config and the index runs nothing.
  ProcResult r = run_process({"git", "config", "--list", "--show-scope", "--name-only", "-z"}, cwd, 5000, nullptr, env);
  if (!r.spawn_error.empty() || r.code != 0 || r.dropped) return false;
  bool in_repo = false;
  size_t pos = 0;
  auto next = [&](std::string& out) {
    size_t end = r.output.find('\0', pos);
    if (end == std::string::npos) return false;
    out = r.output.substr(pos, end - pos);
    pos = end + 1;
    return true;
  };
  for (std::string scope, key; next(scope);) {
    if (!next(key)) return false;
    if (scope == "system" || scope == "global" || scope == "command") continue;  // the user's own config
    in_repo = true;
    if (!harmless_git_key(key)) return false;
  }
  if (pos != r.output.size()) return false;
  if (!in_repo) return true;
  // Submodules have their own config, which status and diff would use.
  r = run_process({"git", "ls-files", "--format=%(objectmode)", "--", ":/"}, cwd, 5000, nullptr, env);
  return r.spawn_error.empty() && r.code == 0 && !r.dropped && r.output.find("160000") == std::string::npos;
}

}  // namespace

bool is_read_only_command(const std::string& cmd) {
  std::vector<std::string> segments;
  if (cmd.find_first_not_of(" \t") == std::string::npos || !is_simple(cmd, true, &segments)) return false;
  bool globs = false;
  if (has_hidden_words(cmd, globs)) return false;
  for (const auto& seg : segments) {
    std::vector<std::string> w = split_words(seg);
    // One glob can become several arguments, which matters to uniq; git keeps asking for any glob.
    if (globs && !w.empty() && (fs::path(w[0]).filename() == "uniq" || fs::path(w[0]).filename() == "git"))
      return false;
    if (!read_only_segment(w)) return false;
  }
  return true;
}

bool can_auto_run(const std::string& cmd, const std::string& cwd) {
  if (!is_read_only_command(cmd)) return false;
  std::vector<std::string> segments;
  is_simple(cmd, true, &segments);
  return !uses_git(segments) || git_repo_is_harmless(cwd);
}

EnvList git_safe_env() {
  const char* count = std::getenv("GIT_CONFIG_COUNT");  // keep any settings the user passes this way
  int n = count ? std::atoi(count) : 0;
  if (n < 0) n = 0;
  auto idx = [](const char* prefix, int i) { return prefix + std::to_string(i); };
  return {{"GIT_OPTIONAL_LOCKS", "0"},
          {"GIT_NO_LAZY_FETCH", "1"},
          {"GIT_ALLOW_PROTOCOL", "none"},
          {"GIT_CONFIG_COUNT", std::to_string(n + 2)},
          {idx("GIT_CONFIG_KEY_", n), "core.fsmonitor"},
          {idx("GIT_CONFIG_VALUE_", n), "false"},
          {idx("GIT_CONFIG_KEY_", n + 1), "core.hooksPath"},
          {idx("GIT_CONFIG_VALUE_", n + 1), "/dev/null"}};
}

namespace {
// The remembered prefix: the program, plus its subcommand for multi-command tools.
std::vector<std::string> command_prefix(const std::string& cmd) {
  if (!is_simple(cmd, false)) return {};
  std::vector<std::string> w = split_words(cmd);
  if (w.empty() || w[0].empty() || w[0].find('=') != std::string::npos) return {};
  static const std::set<std::string> multi = {"git", "npm", "pnpm", "yarn", "bun", "npx", "cargo", "go",
                                              "make", "docker", "kubectl", "brew", "pip", "pip3", "uv",
                                              "swift", "xcodebuild", "gradle", "mvn", "dotnet", "cmake", "gh"};
  std::vector<std::string> p{w[0]};
  if (multi.count(w[0]) && w.size() > 1 && !w[1].empty() && w[1][0] != '-') p.push_back(w[1]);
  return p;
}
}  // namespace

std::string always_key(const std::string& name, const json::Value& input) {
  if (name != "bash") return name;
  std::vector<std::string> p = command_prefix(input["command"].as_str());
  if (p.empty()) return "";
  std::string key = "bash:";
  for (size_t i = 0; i < p.size(); ++i) key += (i ? " " : "") + p[i];
  return key;
}

std::string always_label(const std::string& name, const json::Value& input) {
  std::string key = always_key(name, input);
  if (key.empty()) return "";
  if (name == "bash") return "`" + key.substr(5) + " …` commands";
  if (name == "write_file" || name == "edit_file") return "all " + name + " calls";
  return "all " + name + " calls";
}

bool always_covers(const std::string& key, const std::string& name, const json::Value& input) {
  if (key == name && name != "bash") return true;
  if (name != "bash" || key.rfind("bash:", 0) != 0) return false;
  return always_key(name, input) == key;
}

std::string tool_path(const ToolContext& ctx, const std::string& name, const json::Value& input) {
  if (name != "read_file" && name != "write_file" && name != "edit_file") return "";
  const std::string& p = input["path"].as_str();
  return p.empty() ? "" : resolve(ctx, p).string();
}

std::string tool_summary(const std::string& name, const json::Value& in) {
  if (name == "bash") return first_line(in["command"].as_str(), 160);
  if (name == "read_file") {
    std::string s = in["path"].as_str();
    if (in.find("offset") || in.find("limit"))
      s += " (" + std::to_string(static_cast<long>(in["offset"].as_num(1))) + "+" +
           std::to_string(static_cast<long>(in["limit"].as_num(kDefaultReadLines))) + ")";
    return s;
  }
  if (name == "write_file")
    return in["path"].as_str() + " (" + std::to_string(in["content"].as_str().size()) + " bytes)";
  if (name == "edit_file") return in["path"].as_str();
  return first_line(in.dump(), 120);
}

ToolResult run_tool(const std::string& name, const json::Value& input, const ToolContext& ctx) {
  if (!input.is_object()) return err("tool input must be a JSON object");
  try {
    if (name == "read_file") return read_file(input, ctx);
    if (name == "write_file") return write_file(input, ctx);
    if (name == "edit_file") return edit_file(input, ctx);
    if (name == "bash") return bash(input, ctx);
  } catch (const std::exception& ex) {
    return err(std::string("tool failed: ") + ex.what());
  }
  return err("unknown tool: " + name);
}

}  // namespace ax
