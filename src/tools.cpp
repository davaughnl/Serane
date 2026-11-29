#include "tools.hpp"

#include "rpc.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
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
  static const std::atomic<bool> never{false};
  const std::atomic<bool>& cancel = ctx.cancel ? *ctx.cancel : never;
  ToolResult e;
  std::string cmd;
  if (!get_str(in, "command", cmd, e)) return e;
  long timeout_ms = static_cast<long>(in["timeout_ms"].as_num(120000));
  if (timeout_ms <= 0) timeout_ms = 120000;
  if (timeout_ms > 600000) timeout_ms = 600000;

  int fds[2];
  if (!make_pipe(fds)) return err("pipe() failed");
  int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
  std::string spawn_error;
  SpawnSpec spec;
  spec.argv = {access("/bin/bash", X_OK) == 0 ? "/bin/bash" : "/bin/sh", "-c", cmd};
  spec.cwd = ctx.cwd;
  spec.stdin_fd = devnull;
  spec.stdout_fd = fds[1];
  spec.stderr_fd = fds[1];
  pid_t pid = spawn_child(spec, spawn_error);  // own process group: we kill the whole tree
  if (devnull >= 0) close(devnull);
  close(fds[1]);
  if (pid < 0) {
    close(fds[0]);
    return err(spawn_error);
  }
  fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);

  std::string out;
  size_t dropped = 0;
  auto start = std::chrono::steady_clock::now();
  bool timed_out = false, interrupted = false, exited = false;
  int status = 0;
  char buf[16384];

  auto drain = [&] {
    for (;;) {
      ssize_t r = read(fds[0], buf, sizeof buf);
      if (r <= 0) return r;
      size_t room = out.size() < kMaxCapture ? kMaxCapture - out.size() : 0;
      size_t take = static_cast<size_t>(r) < room ? static_cast<size_t>(r) : room;
      out.append(buf, take);
      dropped += static_cast<size_t>(r) - take;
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
    if (cancel.load()) { interrupted = true; break; }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    if (ms > timeout_ms) { timed_out = true; break; }
  }
  close(fds[0]);
  if (!exited) {
    if (timed_out || interrupted) kill(-pid, SIGKILL);
    // Output closed but the child may still run; keep honoring timeout/cancel.
    while (waitpid(pid, &status, WNOHANG) != pid) {
      auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
      if (!timed_out && ms > timeout_ms) timed_out = true;
      if (!interrupted && cancel.load()) interrupted = true;
      if (timed_out || interrupted) kill(-pid, SIGKILL);
      usleep(20000);
    }
  }

  if (dropped) out += "\n[" + std::to_string(dropped) + " more bytes not captured]";
  std::string text = clip(out);
  if (text.empty()) text = "(no output)";
  if (timed_out) return err(text + "\n[command timed out after " + std::to_string(timeout_ms) + " ms]");
  if (interrupted) return err(text + "\n[command interrupted by user]");
  int code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
  if (code != 0) return {text + "\n[exit code: " + std::to_string(code) + "]", true};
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
  char quote = 0;
  for (char c : s) {
    if (quote) {
      if (c == quote) quote = 0;
      else cur.push_back(c);
    } else if (c == '\'' || c == '"') {
      quote = c;
    } else if (c == ' ' || c == '\t') {
      if (!cur.empty()) out.push_back(std::move(cur)), cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) out.push_back(std::move(cur));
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
    if (c == '\n' || c == '\r') return false;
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

bool has_any(const std::vector<std::string>& w, std::initializer_list<const char*> bad) {
  for (const auto& x : w)
    for (const char* b : bad)
      if (x == b || (x.rfind(b, 0) == 0 && x.size() > std::strlen(b) && x[std::strlen(b)] == '=')) return true;
  return false;
}

bool read_only_segment(const std::vector<std::string>& w) {
  if (w.empty()) return false;
  std::string prog = w[0];
  if (prog.find('=') != std::string::npos) return false;  // VAR=x cmd
  if (size_t slash = prog.rfind('/'); slash != std::string::npos) prog = prog.substr(slash + 1);
  static const std::set<std::string> plain = {
      "ls", "pwd", "cat", "head", "tail", "wc", "grep", "egrep", "fgrep", "tree", "file", "stat", "du", "df",
      "which", "whereis", "type", "echo", "printf", "date", "uname", "whoami", "id", "hostname", "basename",
      "dirname", "realpath", "readlink", "uniq", "cut", "tr", "diff", "cmp", "jq", "true", "nl", "column",
      "md5", "md5sum", "shasum", "sha256sum", "sw_vers", "ps", "rg", "find", "fd", "sort", "ag"};
  if (!plain.count(prog) && prog != "git") return false;
  if (prog == "find" && has_any(w, {"-exec", "-execdir", "-ok", "-okdir", "-delete", "-fprint", "-fprint0",
                                     "-fprintf", "-fls"}))
    return false;
  if (prog == "rg" && has_any(w, {"--pre", "--pre-glob"})) return false;
  if (prog == "fd" && has_any(w, {"-x", "--exec", "-X", "--exec-batch"})) return false;
  if ((prog == "sort" || prog == "tree") && has_any(w, {"-o", "--output"})) return false;
  if (prog == "git") {
    size_t i = 1;
    while (i < w.size() && w[i] == "--no-pager") ++i;
    if (i >= w.size()) return false;
    const std::string& sub = w[i];
    static const std::set<std::string> git_ro = {"status", "diff", "log", "show", "blame", "ls-files", "rev-parse",
                                                 "describe", "shortlog", "grep", "ls-tree", "cat-file"};
    if (has_any(w, {"--output", "--ext-diff", "-o"})) return false;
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
    if (sub == "stash") return i + 1 < w.size() && w[i + 1] == "list";
    return false;
  }
  return true;
}

}  // namespace

bool is_read_only_command(const std::string& cmd) {
  std::vector<std::string> segments;
  if (cmd.find_first_not_of(" \t") == std::string::npos || !is_simple(cmd, true, &segments)) return false;
  for (const auto& seg : segments)
    if (!read_only_segment(split_words(seg))) return false;
  return true;
}

namespace {
// The remembered prefix: the program, plus its subcommand for multi-command tools.
std::vector<std::string> command_prefix(const std::string& cmd) {
  if (!is_simple(cmd, false)) return {};
  std::vector<std::string> w = split_words(cmd);
  if (w.empty() || w[0].find('=') != std::string::npos) return {};
  static const std::set<std::string> multi = {"git", "npm", "pnpm", "yarn", "bun", "npx", "cargo", "go",
                                              "make", "docker", "kubectl", "brew", "pip", "pip3", "uv",
                                              "swift", "xcodebuild", "gradle", "mvn", "dotnet", "cmake", "gh"};
  std::vector<std::string> p{w[0]};
  if (multi.count(w[0]) && w.size() > 1 && w[1][0] != '-') p.push_back(w[1]);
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
