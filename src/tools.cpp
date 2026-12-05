#include "tools.hpp"

#include "process.hpp"
#include "digest.hpp"
#include "workspace.hpp"
#include "rpc.hpp"

#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <copyfile.h>
#else
#include <sys/xattr.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <map>
#include <random>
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

constexpr size_t kMaxCapture = 4 << 20;      // bytes kept from a command: half from the start, half from the end
constexpr size_t kMaxReadBytes = 16 << 20;   // largest file read_file will load
// What a read shows stays in the conversation and goes with every later request, so a read without a
// limit shows a few hundred lines, not a whole large file.
constexpr int kDefaultReadLines = 600;
constexpr size_t kMaxReadChars = 40000;      // read_file stops at the last line that fits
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

bool write_fd_all(int fd, const std::string& data) {
  for (size_t done = 0; done < data.size();) {
    const ssize_t n = write(fd, data.data() + done, data.size() - done);
    if (n > 0) done += static_cast<size_t>(n);
    else if (n == 0) { errno = EIO; return false; }
    else if (errno != EINTR) return false;
  }
  return true;
}

// Some network filesystems can't sync; that isn't a failed write.
bool sync_fd(int fd) { return fsync(fd) == 0 || errno == EINVAL || errno == ENOTSUP; }

// Gives `to` the owner, permissions, ACL and extended attributes of `from`.
bool copy_metadata(int from, int to, const struct stat& st) {
  struct stat now {};
  if (fstat(to, &now) != 0) return false;
  if ((now.st_uid != st.st_uid || now.st_gid != st.st_gid) && fchown(to, st.st_uid, st.st_gid) != 0) return false;
#ifdef __APPLE__
  if (fcopyfile(from, to, nullptr, COPYFILE_ACL | COPYFILE_XATTR) != 0) return false;
#else
  const ssize_t size = flistxattr(from, nullptr, 0);
  if (size < 0 && errno != ENOTSUP) return false;
  if (size > 0) {
    std::string names(static_cast<size_t>(size), '\0');
    const ssize_t got = flistxattr(from, names.data(), names.size());
    if (got < 0) return false;
    names.resize(static_cast<size_t>(got));
    for (size_t pos = 0; pos < names.size(); pos += std::strlen(names.c_str() + pos) + 1) {
      const char* name = names.c_str() + pos;
      const ssize_t len = fgetxattr(from, name, nullptr, 0);
      if (len < 0) return false;
      std::string value(static_cast<size_t>(len), '\0');
      if (fgetxattr(from, name, value.data(), value.size()) != len) return false;
      // New files usually get the right SELinux label by themselves.
      if (fsetxattr(to, name, value.data(), value.size(), 0) != 0 && std::strcmp(name, "security.selinux") != 0)
        return false;
    }
  }
#endif
  return fchmod(to, st.st_mode & 07777) == 0;  // last: changing the owner can clear bits
}

// For files that can't be replaced by a rename. Nothing is cut off until all of
// the new content is written, and the old content is put back if that fails.
bool write_in_place(const fs::path& p, const std::string& data, bool regular, std::string& error,
                    const std::function<std::string()>& before_replace) {
  std::string old;
  if (regular && !read_all(p, old, error)) return false;  // couldn't be put back
  if (before_replace && !(error = before_replace()).empty()) return false;
  const int fd = open(p.c_str(), O_WRONLY | O_CLOEXEC);
  if (fd < 0) { error = "cannot write " + p.string() + ": " + std::strerror(errno); return false; }
  bool ok = write_fd_all(fd, data) && (!regular || (ftruncate(fd, static_cast<off_t>(data.size())) == 0 && sync_fd(fd)));
  int why = errno;
  if (!ok) {
    error = "write failed for " + p.string() + ": " + std::strerror(why);
    if (regular) {
      const bool restored = lseek(fd, 0, SEEK_SET) == 0 && write_fd_all(fd, old) &&
                            ftruncate(fd, static_cast<off_t>(old.size())) == 0 && sync_fd(fd);
      error += restored ? " (its old content was kept)" : " (THE FILE MAY BE DAMAGED: its old content couldn't be put back)";
    }
  }
  if (close(fd) != 0 && ok) {
    error = "write failed for " + p.string() + ": " + std::strerror(errno);
    ok = false;
  }
  return ok;
}

}  // namespace

// Follows symlinks at the end of `p`, even to a file that doesn't exist yet. Approvals use this too,
// so they check the file that would be written.
static bool follow_links(fs::path& p) {
  std::error_code ec;
  for (int hops = 0; fs::is_symlink(fs::symlink_status(p, ec)); ++hops) {
    const fs::path to = fs::read_symlink(p, ec);
    if (ec || hops >= 40) return false;
    // Not lexically_normal(): in link/.., the link has to be followed first.
    p = to.is_absolute() ? to : p.parent_path() / to;
  }
  return true;
}

bool write_all(const std::string& path, const std::string& data, std::string& error,
               const std::function<std::string()>& before_replace) {
  // Write to the file a symlink leads to, and keep the link.
  fs::path p = path;
  std::error_code ec;
  if (!follow_links(p)) { error = "cannot follow the link " + path; return false; }
  auto fail = [&](const char* what) {
    error = std::string(what) + " " + p.string() + ": " + std::strerror(errno);
    return false;
  };
  struct stat st {};
  const bool exists = stat(p.c_str(), &st) == 0;
  if (!exists && errno != ENOENT) return fail("cannot write");
  if (exists && S_ISDIR(st.st_mode)) { errno = EISDIR; return fail("cannot write"); }
  // A rename only needs access to the folder, so check the file itself.
  if (exists && access(p.c_str(), W_OK) != 0) return fail("cannot write");
  if (exists && !S_ISREG(st.st_mode)) return write_in_place(p, data, false, error, before_replace);
  if (exists && st.st_nlink > 1) return write_in_place(p, data, true, error, before_replace);  // keep its other names in step
  if (!exists && p.has_parent_path()) fs::create_directories(p.parent_path(), ec);

  // Write a new file next to it, then swap it in: a failure leaves the old one untouched.
  std::random_device rnd;
  fs::path tmp;
  int fd = -1;
  for (int tries = 0; fd < 0 && tries < 10; ++tries) {
    tmp = p.parent_path() / (".ax-tmp-" + std::to_string(rnd()));
    fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, exists ? 0600 : 0666);
    if (fd < 0 && errno != EEXIST) break;
  }
  if (fd < 0) return exists && (errno == EACCES || errno == EPERM) ? write_in_place(p, data, true, error, before_replace) : fail("cannot write");
  if (exists) {
    const int from = open(p.c_str(), O_RDONLY | O_CLOEXEC);
    const bool copied = from >= 0 && copy_metadata(from, fd, st);
    if (from >= 0) close(from);
    if (!copied) {
      close(fd);
      unlink(tmp.c_str());
      return write_in_place(p, data, true, error, before_replace);
    }
  }
  bool ok = write_fd_all(fd, data) && sync_fd(fd);
  int why = errno;
  if (close(fd) != 0 && ok) {
    ok = false;
    why = errno;
  }
  if (ok && before_replace && !(error = before_replace()).empty()) {
    unlink(tmp.c_str());
    return false;
  }
  if (ok && rename(tmp.c_str(), p.c_str()) != 0) {
    ok = false;
    why = errno;
  }
  if (ok) return true;
  unlink(tmp.c_str());
  errno = why;
  return fail("write failed for");
}

ProcResult run_process(const std::vector<std::string>& argv, const std::string& cwd, long timeout_ms,
                       const std::atomic<bool>* cancel_flag, const EnvList& env, const OutputSink& sink,
                       bool new_session, int stdin_fd, int stderr_fd) {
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
  spec.stdin_fd = stdin_fd >= 0 ? stdin_fd : devnull;
  spec.stdout_fd = fds[1];
  spec.stderr_fd = stderr_fd >= 0 ? stderr_fd : fds[1];
  spec.new_session = new_session;
  pid_t pid = spawn_child(spec, res.spawn_error);  // own process group: we kill the whole tree
  if (devnull >= 0) close(devnull);
  close(fds[1]);
  if (pid < 0) {
    close(fds[0]);
    if (res.spawn_error.empty()) res.spawn_error = "spawn failed";
    return res;
  }
  fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);

  std::string& out = res.output;  // the first half of the limit
  std::string tail;               // what follows; only its last half-limit bytes are kept
  constexpr size_t kHalf = kMaxCapture / 2;
  bool stopped = false;  // by the sink
  auto start = std::chrono::steady_clock::now();
  bool exited = false;
  int status = 0;
  char buf[16384];

  // Wake when the child exits instead of finding out on a timer: it closes its
  // output slightly before it can be reaped, so a timer would delay most calls.
  pollfd exit_pfd{open_exit_fd(pid), POLLIN, 0};  // poll() ignores an fd of -1
  int backoff_ms = 1;                             // without an exit fd: 1, 2, 4... up to the usual wait
  auto wait_ms = [&](int max_ms) {
    if (exit_pfd.fd >= 0) return max_ms;
    int ms = std::min(backoff_ms, max_ms);
    backoff_ms = std::min(backoff_ms * 2, 50);
    return ms;
  };
  auto reap = [&] {
    // The exit event can arrive just before the child can be reaped, so wait for it then.
    const int flags = (exit_pfd.revents & POLLIN) ? 0 : WNOHANG;
    pid_t w;
    do w = waitpid(pid, &status, flags);
    while (w < 0 && errno == EINTR);
    if (w < 0) status = 127 << 8;  // status lost (SIGCHLD ignored by our parent): not a success
    return w != 0;
  };

  auto drain = [&] {
    for (;;) {
      ssize_t r = read(fds[0], buf, sizeof buf);
      if (r <= 0) return r;
      const size_t n = static_cast<size_t>(r);
      if (sink) {
        if (!sink(std::string_view(buf, n))) {
          stopped = true;
          return r;
        }
        continue;
      }
      const size_t take = std::min(n, kHalf - out.size());
      out.append(buf, take);
      tail.append(buf + take, n - take);
      if (tail.size() > kHalf + (1 << 20)) {
        res.dropped += tail.size() - kHalf;
        tail.erase(0, tail.size() - kHalf);
      }
    }
  };

  for (;;) {
    pollfd pfds[2] = {{fds[0], POLLIN, 0}, exit_pfd};
    poll(pfds, 2, wait_ms(50));
    exit_pfd.revents = pfds[1].revents;
    ssize_t r = drain();
    if (stopped) break;
    if (r == 0) break;  // EOF: every writer closed
    if (reap()) {
      // Child exited; background jobs may still hold the pipe, so drain what
      // is buffered and stop instead of waiting for EOF.
      exited = true;
      poll(pfds, 1, 20);
      drain();
      break;
    }
    if (cancel.load()) { res.interrupted = true; break; }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    if (ms > timeout_ms) { res.timed_out = true; break; }
  }
  close(fds[0]);
  if (!exited) {
    if (res.timed_out || res.interrupted || stopped) kill(-pid, SIGKILL);
    // Output closed but the child may still run; keep honoring timeout/cancel.
    backoff_ms = 1;
    while (!reap()) {
      auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
      if (!res.timed_out && ms > timeout_ms) res.timed_out = true;
      if (!res.interrupted && cancel.load()) res.interrupted = true;
      if (res.timed_out || res.interrupted) kill(-pid, SIGKILL);
      poll(&exit_pfd, 1, wait_ms(20));
    }
  }
  if (exit_pfd.fd >= 0) close(exit_pfd.fd);
  if (tail.size() > kHalf) {
    res.dropped += tail.size() - kHalf;
    tail.erase(0, tail.size() - kHalf);
  }
  out += tail;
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

  ToolResult res;
  res.file_digest = sha256(data);
  std::string& out = res.text;
  long lineno = 0, shown = 0;
  bool full = false;
  size_t pos = 0;
  char num[16];
  while (pos <= data.size()) {
    size_t nl = data.find('\n', pos);
    size_t end = nl == std::string::npos ? data.size() : nl;
    if (nl == std::string::npos && pos == data.size()) break;  // trailing newline
    ++lineno;
    std::string_view line(data.data() + pos, end - pos);
    if (shown > 0 && out.size() + std::min(line.size(), kMaxLineLen) + 32 > kMaxReadChars) full = true;
    if (lineno >= offset && shown < limit && !full) {
      std::snprintf(num, sizeof num, "%6ld\t", lineno);
      out += num;
      if (line.size() > kMaxLineLen) {
        out.append(line.substr(0, kMaxLineLen));
        out += " [line truncated]";
        if (!res.cut_line) res.cut_line = lineno;
      } else {
        out.append(line);
      }
      out.push_back('\n');
      ++shown;
    }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  if (offset > lineno)
    return err("offset " + std::to_string(offset) + " is past the end of " + path + " (" + std::to_string(lineno) +
               (lineno == 1 ? " line)" : " lines)"));
  res.first_line = offset;
  res.last_line = offset + shown - 1;
  res.total_lines = lineno;
  if (lineno >= offset + shown)
    out += "[" + std::to_string(lineno) + " lines total; showing " + std::to_string(offset) + "-" +
           std::to_string(offset + shown - 1) + ". Use offset/limit to read more.]\n";
  return res;
}

ToolResult write_file(const Value& in, const ToolContext& ctx) {
  ToolResult e;
  std::string path, content;
  if (!get_str(in, "path", path, e) || !get_str(in, "content", content, e)) return e;
  std::string error;
  if (!write_all(resolve(ctx, path), content, error, ctx.before_replace)) return err(error);
  ToolResult result{"Wrote " + std::to_string(content.size()) + " bytes to " + path, false};
  result.file_digest = sha256(content);
  return result;
}

// Turns \r\n into \n. A lone \r is kept.
std::string fold_crlf(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i)
    if (s[i] != '\r' || i + 1 >= s.size() || s[i + 1] != '\n') out.push_back(s[i]);
  return out;
}

struct Span {
  size_t begin, end;
};

std::vector<Span> find_spans(const std::string& data, const std::string& text) {
  std::vector<Span> out;
  for (size_t pos = data.find(text); pos != std::string::npos; pos = data.find(text, pos + text.size()))
    out.push_back({pos, pos + text.size()});
  return out;
}

// Moves spans of fold_crlf(data) to the same text in data.
void unfold_spans(const std::string& data, std::vector<Span>& spans) {
  size_t i = 0, folded = 0;
  auto to_data = [&](size_t target) {
    while (folded < target) {
      if (data[i] == '\r' && i + 1 < data.size() && data[i + 1] == '\n') ++i;
      ++i;
      ++folded;
    }
    return i;
  };
  for (Span& s : spans) {
    s.begin = to_data(s.begin);
    s.end = to_data(s.end);
  }
}

// Whether the text at a span uses \r\n: decided by the first line ending in
// it, else the next one after it, else the last one before it.
bool uses_crlf(const std::string& data, const Span& s) {
  size_t nl = data.find('\n', s.begin);
  if (nl == std::string::npos && s.begin > 0) nl = data.rfind('\n', s.begin - 1);
  return nl != std::string::npos && nl > 0 && data[nl - 1] == '\r';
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

  // \n and \r\n match each other: models usually write \n whatever the file uses.
  const bool old_crlf = old_s.find("\r\n") != std::string::npos;
  const bool fold = old_crlf || data.find("\r\n") != std::string::npos;
  std::vector<Span> spans;
  if (!fold) {
    spans = find_spans(data, old_s);
  } else {
    const std::string folded = fold_crlf(data);
    spans = find_spans(folded, fold_crlf(old_s));
    if (spans.empty() && old_s.back() == '\r') {
      // Copied up to the \r of a \r\n: use the whole line ending in both strings.
      old_s.back() = '\n';
      if (!new_s.empty() && new_s.back() == '\r') new_s.pop_back();
      new_s.push_back('\n');
      spans = find_spans(folded, fold_crlf(old_s));
    }
    unfold_spans(data, spans);
  }
  const size_t count = spans.size();
  if (count == 0)
    return err("old_string not found in " + path +
               ". It must match exactly, including whitespace. Re-read the file and retry.");
  if (count > 1 && !all)
    return err("old_string appears " + std::to_string(count) + " times in " + path +
               ". Add surrounding context to make it unique, or set replace_all.");

  const std::string new_lf = fold_crlf(new_s);
  std::string new_crlf;
  for (char c : new_lf) {
    if (c == '\n') new_crlf.push_back('\r');
    new_crlf.push_back(c);
  }
  std::string out;
  size_t last = 0;
  for (const Span& s : spans) {
    out.append(data, last, s.begin - last);
    // In \n text, a new \r\n is deliberate unless old_string had \r\n too.
    out += fold && uses_crlf(data, s) ? new_crlf : old_crlf ? new_lf : new_s;
    last = s.end;
  }
  out.append(data, last, std::string::npos);
  if (out == data)
    return err("no change: only the line endings differ, and edit_file keeps the file's. Use bash to convert them.");
  const auto original = sha256(data);
  const auto version = stamp_of(p);
  auto guard = [&]() -> std::string {
    if (stamp_of(p) != version || file_digest(p) != original)
      return "Not edited: " + path + " changed while the edit was prepared. Re-read it and retry.";
    return "";
  };
  if (!write_all(p, out, error, guard)) return err(error);
  ToolResult result{"Edited " + path + " (" + std::to_string(all ? count : 1) + " replacement" +
              ((all ? count : 1) == 1 ? "" : "s") + ")",
          false};
  result.file_digest = sha256(out);
  return result;
}

std::string first_line(const std::string& s, size_t max = 100) {
  std::string l = s.substr(0, s.find('\n'));
  if (l.size() > max) l = l.substr(0, max) + "…";
  else if (l.size() < s.size()) l += " …";
  return l;
}

}  // namespace

namespace {

std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// Files and folders that usually hold credentials. Compared in lower case:
// macOS file systems usually ignore case.
bool secret_name(const fs::path& p) {
  static const std::set<std::string> dirs = {".ssh", ".aws", ".gnupg", ".kube", ".azure", ".docker"};
  static const std::set<std::string> files = {
      ".env", ".envrc", ".netrc", "_netrc", ".pgpass", ".npmrc", ".pypirc", ".git-credentials", ".htpasswd",
      "credentials", "credentials.json", "chatgpt.json", "id_rsa", "id_dsa", "id_ecdsa", "id_ed25519"};
  static const std::set<std::string> exts = {".pem", ".key", ".p12", ".pfx", ".jks", ".keystore", ".kdbx"};
  std::string parent;
  for (const auto& part : p) {
    const std::string dir = lower(part.string());
    if (dirs.count(dir) || (parent == ".gx-cli" && (dir == "sessions" || dir == "undo"))) return true;  // saved conversations and files
    parent = dir;
  }
  const std::string name = lower(p.filename().string());
  if (files.count(name) || exts.count(fs::path(name).extension().string())) return true;
  if (name.rfind(".env.", 0) != 0) return false;
  const std::string kind = fs::path(name).extension().string();
  return kind != ".example" && kind != ".sample" && kind != ".template" && kind != ".dist";
}

// Whether `real`, with symlinks followed, is in a folder of downloaded dependency or toolchain source.
bool dependency_source(const fs::path& real) {
  const char* home = std::getenv("HOME");
  if (!home || home[0] != '/') return false;
  std::error_code ec;
  const fs::path h = fs::canonical(home, ec);
  if (ec) return false;
  for (const char* d : {".cargo/registry/src", ".rustup/toolchains", "go/pkg/mod"}) {
    const fs::path dir = h / d;
    if (std::mismatch(dir.begin(), dir.end(), real.begin(), real.end()).first == dir.end()) return true;
  }
  return false;
}

// Whether reading `p` needs approval: a secret file, or anything outside cwd once
// symlinks are followed, except dependency source if `dependencies` is set. `p` is used as
// given, because the OS follows a symlink before it applies "..". With must_exist, a path
// that isn't there never asks.
bool sensitive_path(const fs::path& p, const std::string& cwd, bool must_exist, const std::string& log_dir = "",
                    bool dependencies = true) {
  std::error_code ec;
  const fs::path root = fs::weakly_canonical(cwd.empty() ? fs::current_path() : fs::path(cwd), ec);
  if (ec) return true;
  const fs::path full = p.is_absolute() ? p : root / p;
  if (full == "/dev/null") return false;
  const bool missing = fs::symlink_status(full, ec).type() == fs::file_type::not_found;
  if (missing) return !must_exist && secret_name(p);
  const fs::path real = fs::weakly_canonical(full, ec);
  // Checked on the real path, so a link put in log_dir leads nowhere new.
  if (!ec && !log_dir.empty() && real.parent_path() == log_dir) return false;
  if (ec || secret_name(full) || secret_name(real)) return true;
  if (dependencies && dependency_source(real)) return false;
  const auto mismatch = std::mismatch(root.begin(), root.end(), real.begin(), real.end());
  return mismatch.first != root.end();
}

// Whether "always" may cover writing to `path`: an ordinary file in cwd once symlinks are followed,
// whether or not it exists yet. Not secrets, and nothing hidden, since hidden files often hold settings
// that run commands (.git/hooks, .mcp.json, .vscode, .husky).
bool ordinary_write(const std::string& path, const std::string& cwd) {
  if (path.empty()) return false;
  std::error_code ec;
  const fs::path root = fs::canonical(cwd.empty() ? fs::current_path() : fs::path(cwd), ec);
  if (ec) return false;
  fs::path target = path;
  if (!follow_links(target)) return false;
  const fs::path real = fs::weakly_canonical(target, ec);
  if (ec || secret_name(path) || secret_name(real)) return false;

  auto inside = [](const fs::path& p, const fs::path& dir) {
    return std::mismatch(dir.begin(), dir.end(), p.begin(), p.end()).first == dir.end();
  };
  if (!inside(real, root)) return false;
  // Much of a home folder can run programs or hold credentials, hidden or not.
  if (const char* home = std::getenv("HOME"); home && *home) {
    const fs::path h = fs::weakly_canonical(home, ec);
    if (ec || inside(h, root)) return false;
  }
  for (const auto& part : real.lexically_relative(root))
    if (part.string()[0] == '.') return false;
  for (const auto& part : root) {  // for when ax runs in one of these
    const std::string name = lower(part.string());
    if (name == ".git" || name == ".gx-cli" || name == ".gx") return false;
  }

  struct stat st {};
  if (stat(real.c_str(), &st) != 0) return errno == ENOENT;
  return S_ISREG(st.st_mode) && st.st_nlink == 1;  // another name for it could be anywhere
}

}  // namespace

bool sensitive_file(const std::string& path, const std::string& cwd) { return sensitive_path(path, cwd, true, "", false); }

void append_note(ToolResult& result, const std::string& note) {
  if (result.content.is_array() && result.content.size() > 0)
    result.content.push(Value(Object{{"type", "text"}, {"text", note}}));
  else
    result.text += "\n\n" + note;
}

json::Value tool_definitions() {
  return Value(Array{
      tool("read_file",
           "Read a text file. Output lines are prefixed with their 1-based line number and a tab "
           "(the prefix is not part of the file). Reads up to 600 lines; use offset and limit for "
           "more, or to read only the part you need.",
           Object{{"path", prop("string", "File path, absolute or relative to the working directory")},
                  {"offset", prop("integer", "1-based line to start reading from")},
                  {"limit", prop("integer", "Maximum number of lines to return")}},
           Array{"path"}),
      tool("write_file",
           "Create or overwrite a file with the given content. Parent directories are created. "
           "All of an existing file must be read with read_file first. Prefer edit_file for changes to existing files.",
           Object{{"path", prop("string", "File path")},
                  {"content", prop("string", "The full file content")}},
           Array{"path", "content"}),
      tool("edit_file",
           "Replace an exact string in a file. old_string must match the file exactly, including "
           "whitespace and indentation, and must be unique unless replace_all is true. \\n and \\r\\n match "
           "each other, and the file's line endings are kept. Read the file "
           "first. Do not include line-number prefixes from read_file.",
           Object{{"path", prop("string", "File path")},
                  {"old_string", prop("string", "Exact text to replace")},
                  {"new_string", prop("string", "Replacement text")},
                  {"replace_all", prop("boolean", "Replace every occurrence (default false)")}},
           Array{"path", "old_string", "new_string"}),
      tool("bash",
           "Run a shell command with bash in the working directory and return stdout and stderr. Use it for "
           "search, builds, tests, servers and git. If it is still running after wait_ms, it keeps running and "
           "you get its process number for the process tool. Color codes and progress redraws are removed, and runs "
           "of identical lines are counted. Output over 10000 characters is truncated in the middle, keeping lines "
           "there that mention errors or warnings, and the result says which file has all of it. There is no input "
           "unless tty is true.",
           Object{{"command", prop("string", "The command to run")},
                  {"wait_ms", prop("integer", "How long to wait for it to finish, in milliseconds (default "
                                              "120000, or 10000 with tty; max 600000). Use a few seconds for servers and watchers")},
                  {"preview", prop("boolean", "Set false if you need the usual command output instead of a compact build preview")},
                  {"tty", prop("boolean", "Run it in a terminal, for programs that need one or ask for input "
                                          "(REPLs, debuggers, prompts). Returns once it has been quiet for a "
                                          "second. Not for full-screen programs (default false)")}},
           Array{"command"}),
      tool("process",
           "Check, wait for, type into or stop a process that bash left running. Returns its new output and "
           "status when the process ends, when wait_ms runs out or, if it has a terminal, when new output has "
           "been quiet for a second. You are told when a background process ends, so there is no need to poll: "
           "do other work, or wait with a long wait_ms.",
           Object{{"id", prop("integer", "The process number")},
                  {"input", prop("string", "Text to type; only for processes started with tty. Sent exactly as "
                                           "given, so end a line with \\n to press Enter. \\u0003 is Ctrl-C and "
                                           "\\u0004 is Ctrl-D")},
                  {"wait_ms", prop("integer", "How long to wait at most, in milliseconds (default 10000 with input, "
                                              "otherwise 30000; 0 checks at once; max 600000)")},
                  {"stop", prop("boolean", "Stop it and everything it started")}},
           Array{"id"}),
  });
}

json::Value mcp_tool_definition() {
  Value def = tool("mcp",
                   "Find and call tools of the user's MCP servers, which are listed between ax-tools tags. \"search\" finds tools by "
                   "what they do and gives their definitions; with a server and no query, it lists that server's tools. "
                   "\"describe\" gives one tool's definition. \"call\" calls one. You must have seen a tool's definition before you "
                   "call it: if you haven't, the call isn't run and you get the definition instead. "
                   "For several calls, or results you only need part of, let a bash command (without tty) call tools and print "
                   "just what you need: \"$GX_BIN\" mcp call <tool> '<input as JSON>' prints a result's data (as JSON if it's "
                   "structured). Use - as the input to read it from stdin. It exits with 1 if the tool failed and 3 if it "
                   "wasn't run. This stops working when bash stops waiting, so don't use it in the background.",
                   Object{{"action", prop("string", "What to do")},
                          {"query", prop("string", "search: a few words for what the tool does")},
                          {"server", prop("string", "search: only this server")},
                          {"tool", prop("string", "describe and call: the tool's full name, mcp__<server>__<tool>")},
                          {"input", prop("object", "call: the tool's input, as its definition says")}},
                   Array{"action"});
  def.find("input_schema")->find("properties")->find("action")->set("enum", Value(Array{"search", "describe", "call"}));
  return def;
}

bool unwrap_mcp(const std::string& name, const Value& input, std::string& tool, Value& tool_input) {
  // Only MCP tools, so this can't be another way to run ax's own.
  if (name != "mcp" || input["action"].as_str() != "call" || input["tool"].as_str().rfind("mcp__", 0) != 0) return false;
  const Value* given = input.find("input");
  Value args = given && !given->is_null() ? *given : Value(Object{});
  if (args.is_string()) {  // some models send it as text
    Value parsed;
    if (json::try_parse(args.as_str(), parsed)) args = std::move(parsed);
  }
  if (!args.is_object()) return false;
  tool = input["tool"].as_str();
  tool_input = std::move(args);
  return true;
}

namespace {

// The gx app puts all of its tools behind this one, which can do anything from reading a page to running commands.
bool is_gx_wrapper(const std::string& name) {
  static const std::string end = "__gx_use_tool";
  return name.rfind("mcp__", 0) == 0 && name.size() > end.size() &&
         name.compare(name.size() - end.size(), end.size(), end) == 0;
}

// The ordinary ways to use a page, which "always" covers together.
bool browser_control(const std::string& tool) {
  return tool == "browser_open" || tool == "browser_navigate" || tool == "browser_click" || tool == "browser_type" ||
         tool == "browser_press";
}

}  // namespace

std::string gx_tool(const std::string& name, const Value& input) {
  if (!is_gx_wrapper(name)) return "";
  const Value* found = nullptr;
  for (const auto& [key, value] : input.members()) {
    if (key != "name") continue;
    if (found) return "";  // we would use the first and the app the last
    found = &value;
  }
  if (!found || !found->is_string()) return "";
  const std::string& tool = found->as_str();
  for (const char c : tool)
    if (!std::islower(static_cast<unsigned char>(c)) && !std::isdigit(static_cast<unsigned char>(c)) && c != '_') return "";
  return tool.size() > 64 ? "" : tool;
}

bool gx_tool_only_reads(const std::string& name, const Value& input) {
  if (name == "mcp__gx-browser__gx_search_tools") return true;
  if (name != "mcp__gx-browser__gx_use_tool") return false;
  // Not terminal_read: the user's own terminal can show anything. Not browser_eval: it runs code.
  static const std::set<std::string> reads = {"browser_read", "browser_find", "browser_console", "browser_network",
                                              "browser_screenshot", "terminal_list"};
  return reads.count(gx_tool(name, input)) > 0;
}

bool is_builtin_tool(const std::string& name) {
  return name == "read_file" || name == "write_file" || name == "edit_file" || name == "bash" ||
         name == "process";
}

namespace {
// Anything but an explicit no, so a value of the wrong type can't skip an approval.
bool wants_terminal(const Value& input) {
  const Value* v = input.find("tty");
  return v && !v->is_null() && !(v->is_bool() && !v->as_bool());
}
}  // namespace

bool tool_needs_approval(const std::string& name, const Value& input, const std::string& cwd,
                         const std::string& log_dir) {
  if (name == "bash") return wants_terminal(input) || !can_auto_run(input["command"].as_str(), cwd, log_dir);
  if (name == "process") {  // typing can run anything; checking on or stopping our own processes can't
    const Value* v = input.find("input");
    return v && !v->is_null() && !(v->is_string() && v->as_str().empty());
  }
  if (name != "read_file") return true;
  const std::string path = tool_path(ToolContext{cwd, nullptr}, name, input);
  return !path.empty() && sensitive_path(path, cwd, true, log_dir);
}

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

// One command: no pipes, chaining, redirection, substitution, backgrounding, escapes or newlines.
bool is_simple(const std::string& cmd) {
  char quote = 0;
  for (size_t i = 0; i < cmd.size(); ++i) {
    const char c = cmd[i];
    if (c == '\n' || c == '\r' || c == '\0') return false;
    if (quote == '\'') {
      if (c == '\'') quote = 0;
      continue;
    }
    if (c == '\\' || c == '`') return false;
    if (c == '$' && i + 1 < cmd.size() && (cmd[i + 1] == '(' || cmd[i + 1] == '{')) return false;
    if (quote == '"') {
      if (c == '"') quote = 0;
    } else if (c == '\'' || c == '"') {
      quote = c;
    } else if (std::strchr(";&|<>", c)) {
      return false;
    }
  }
  return !quote;
}

// Handles the redirection at cmd[i], which is '>' (or the '&' of "&>"): only to /dev/null, or between
// stdout and stderr, so it can't write a file. Takes it out of `cur`, and moves i to its last character.
bool skip_redirect(const std::string& cmd, size_t& i, std::string& cur) {
  const bool both = cmd[i] == '&';
  size_t j = i + (both ? 2 : 1);
  if (!both) {  // digits are the descriptor only if they are the whole word
    const size_t blank = cur.find_last_of(" \t");
    const size_t start = blank == std::string::npos ? 0 : blank + 1;
    const std::string word = cur.substr(start);
    if (word == "1" || word == "2") cur.resize(start);
    else if (!word.empty() && word.find_first_not_of("0123456789") == std::string::npos) return false;
  }
  if (!both && j + 1 < cmd.size() && cmd[j] == '&' && (cmd[j + 1] == '1' || cmd[j + 1] == '2')) {
    j += 2;
  } else {
    if (j < cmd.size() && cmd[j] == '>') ++j;
    while (j < cmd.size() && (cmd[j] == ' ' || cmd[j] == '\t')) ++j;
    static const std::string null = "/dev/null";
    if (cmd.compare(j, null.size(), null) != 0) return false;
    j += null.size();
  }
  if (j < cmd.size() && !std::strchr(" \t\n;|&", cmd[j])) return false;  // /dev/null/../x, 2>&1x
  cur.push_back(' ');
  i = j - 1;
  return true;
}

// Splits a command at unquoted | || && ; and newlines, without comments and harmless redirections.
// False if it has anything else that isn't a plain command: substitution, backgrounding, other
// redirections, escapes, or quotes that span lines. Every part has to be checked by itself.
bool split_commands(const std::string& cmd, std::vector<std::string>& segments) {
  if (cmd.find('\0') != std::string::npos || cmd.find('\r') != std::string::npos) return false;
  segments.clear();
  char quote = 0;
  std::string cur;
  auto end_segment = [&] {
    if (cur.find_first_not_of(" \t") != std::string::npos) segments.push_back(cur);
    cur.clear();
  };
  for (size_t i = 0; i < cmd.size(); ++i) {
    const char c = cmd[i];
    const char next = i + 1 < cmd.size() ? cmd[i + 1] : '\0';
    if (quote) {
      if (c == '\n') return false;
      if (quote == '"') {
        if (c == '`' || (c == '$' && (next == '(' || next == '{'))) return false;
        // Before any other character, a backslash in double quotes is just a backslash: "a\|b".
        if (c == '\\' && (next == '\0' || std::strchr("$`\"\\\n", next))) return false;
      }
      if (c == quote) quote = 0;
      cur.push_back(c);
    } else if (c == '\\' || c == '`' || c == '<') {
      return false;
    } else if (c == '$' && (next == '(' || next == '{')) {
      return false;
    } else if (c == '#' && (cur.empty() || cur.back() == ' ' || cur.back() == '\t')) {
      while (i + 1 < cmd.size() && cmd[i + 1] != '\n') ++i;
    } else if (c == '>' || (c == '&' && next == '>')) {
      if (!skip_redirect(cmd, i, cur)) return false;
    } else if (c == ';' || c == '\n') {
      end_segment();
    } else if (c == '|' || (c == '&' && next == '&')) {
      if (next == c) ++i;
      end_segment();
    } else if (c == '&') {
      return false;
    } else {
      if (c == '\'' || c == '"') quote = c;
      cur.push_back(c);
    }
  }
  if (quote) return false;
  end_segment();
  return !segments.empty();
}

// Whether a sed script only chooses which lines to print: p, d, q or =, each after line numbers, $ or
// plain /patterns/. Patterns can't have \ or [, so where they end is never in doubt. Other commands
// can write files (w, s///w) or run programs (e, s///e).
bool sed_only_prints(const std::string& script) {
  size_t i = 0;
  auto digits = [&] {
    const size_t start = i;
    while (i < script.size() && std::isdigit(static_cast<unsigned char>(script[i]))) ++i;
    return i > start;
  };
  auto address = [&] {
    if (i >= script.size()) return false;
    if (script[i] == '$') return ++i, true;
    if (script[i] != '/') return digits();
    const size_t end = script.find_first_of("/\\[\n", i + 1);
    if (end == std::string::npos || script[end] != '/') return false;
    i = end + 1;
    return true;
  };
  auto blanks = [&] { while (i < script.size() && script[i] == ' ') ++i; };
  bool any = false;
  for (;;) {
    while (i < script.size() && (script[i] == ' ' || script[i] == ';')) ++i;
    if (i == script.size()) return any;
    if (address() && i < script.size() && script[i] == ',') {
      ++i;
      if (i < script.size() && script[i] == '+') {
        ++i;
        if (!digits()) return false;
      } else if (!address()) {
        return false;
      }
    }
    blanks();
    if (i == script.size() || !std::strchr("pdq=", script[i])) return false;
    ++i;
    blanks();
    if (i < script.size() && script[i] != ';') return false;
    any = true;
  }
}

bool read_only_sed(const std::vector<std::string>& w) {
  size_t i = 1;
  while (i < w.size() && (w[i] == "-n" || w[i] == "-E" || w[i] == "-nE" || w[i] == "-En")) ++i;
  if (i < w.size() && (w[i] == "-e" || w[i] == "-ne")) ++i;
  if (i >= w.size() || !sed_only_prints(w[i])) return false;
  for (++i; i < w.size(); ++i)  // GNU sed takes options, such as -i, after the files too
    if (w[i].empty() || w[i][0] == '-') return false;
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
    for (const char* prog : {"ls", "pwd", "echo", "true", "false", "type", "uname", "whoami", "id", "ps", "sw_vers"})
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
  if (prog == "sed") return read_only_sed(w);
  // Changes nothing by itself. can_auto_run() checks where it goes, since later paths depend on it.
  if (w[0] == "cd") return w.size() == 2 && !w[1].empty() && w[1][0] != '-';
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

// True when bash could turn part of a command from split_commands() into words this
// parser never sees. `globs` is set if there is any unquoted glob.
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
    if (c == ' ' || c == '\t') {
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
      if (!std::isalnum(static_cast<unsigned char>(word_start)) && !std::strchr("._/~", word_start)) return true;
    }
  }
  return false;
}

// Whether a read-only command could show secrets: it prints environment variables
// or names a path that needs approval. Any word could be
// a path, including an option's attached value or the file in git's REV:FILE.
bool may_show_secrets(const std::string& segment, const std::string& cwd, bool globs, const std::string& log_dir) {
  static const std::set<std::string> no_files = {"echo", "printf", "basename", "dirname", "date", "which",
                                                 "type", "pwd", "true", "uname", "whoami", "hostname", "tr"};
  auto check = [&](const std::string& word, bool git, size_t literal) {  // `literal`: bytes that can't be a pattern
    const std::string rest = word.substr(literal);
    if (globs && rest.find('[') != std::string::npos) return true;  // bash and glob(3) differ on these
    if (globs && rest.find_first_of("*?") != std::string::npos) {
      std::string pattern;
      for (char c : (word[0] != '/' ? cwd + "/" : "") + word.substr(0, literal)) {
        if (std::strchr("*?[]\\", c)) pattern.push_back('\\');
        pattern.push_back(c);
      }
      pattern += rest;
      glob_t g{};
      const int rc = ::glob(pattern.c_str(), 0, nullptr, &g);
      bool found = rc != 0 && rc != GLOB_NOMATCH;  // couldn't tell: ask
      for (size_t i = 0; rc == 0 && !found && i < static_cast<size_t>(g.gl_pathc); ++i)
        found = sensitive_path(g.gl_pathv[i], cwd, true, log_dir);
      globfree(&g);
      if (found) return true;
    }
    return sensitive_path(word, cwd, !git, log_dir);
  };
  auto sensitive = [&](const std::string& word, bool git) {
    if (word.empty()) return false;
    if (word[0] == '~') {
      const std::string home = std::getenv("HOME") ? std::getenv("HOME") : "";
      if ((word.size() > 1 && word[1] != '/') || home.empty() || home[0] != '/') return true;  // ~user, ~+ or ~-
      if (check(home + word.substr(1), git, home.size())) return true;
      // If it was quoted, it's a file here that is really called "~".
    }
    return check(word, git, 0);
  };
  const std::vector<std::string> w = split_words(segment);
  if (w.empty()) return false;
  const std::string prog = fs::path(w[0]).filename().string();
  if (no_files.count(prog)) return false;
  const bool git = prog == "git";  // it can also show files that exist only in its history
  for (size_t i = 1; i < w.size(); ++i) {
    const std::string& word = w[i];
    // Both can print environment variables, API keys included; jq filters can also load files.
    if (prog == "jq")
      for (const char* k : {"env", "ENV", "import", "include"})
        if (word.find(k) != std::string::npos) return true;
    if (prog == "ps" && (word.find('E') != std::string::npos ||
                         (word[0] != '-' && word.find('e') != std::string::npos)))
      return true;
    if (sensitive(word, git)) return true;
    if (word.size() > 2 && word[0] == '-' && word[1] != '-' && sensitive(word.substr(2), git)) return true;
    if (size_t eq = word.find('='); eq != std::string::npos && sensitive(word.substr(eq + 1), git)) return true;
    if (size_t colon = word.rfind(':'); git && colon != std::string::npos && sensitive(word.substr(colon + 1), git))
      return true;
  }
  return false;
}

// Whether `cd` with these words stays in cwd, so that later relative paths mean what they seem to.
bool stays_in(const std::vector<std::string>& w, const std::string& cwd) {
  if (w.size() != 2 || w[1].empty() || w[1][0] != '/') return false;  // others can depend on CDPATH
  std::error_code ec, ec2;
  const fs::path to = fs::canonical(w[1], ec), root = fs::canonical(cwd.empty() ? fs::current_path() : fs::path(cwd), ec2);
  return !ec && !ec2 && to == root;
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
  if (!split_commands(cmd, segments)) return false;
  for (const auto& seg : segments) {
    bool globs = false;
    if (has_hidden_words(seg, globs)) return false;
    const std::vector<std::string> w = split_words(seg);
    if (w.empty()) return false;
    // One glob can become several arguments, or a sed script; git keeps asking for any glob.
    const std::string prog = fs::path(w[0]).filename().string();
    if (globs && (prog == "uniq" || prog == "git" || prog == "sed" || prog == "cd")) return false;
    if (!read_only_segment(w)) return false;
  }
  return true;
}

bool can_auto_run(const std::string& cmd, const std::string& cwd, const std::string& log_dir) {
  if (!is_read_only_command(cmd)) return false;
  std::vector<std::string> segments;
  split_commands(cmd, segments);
  for (const auto& seg : segments) {
    bool globs = false;
    has_hidden_words(seg, globs);
    if (const auto w = split_words(seg); w[0] == "cd" && !stays_in(w, cwd)) return false;
    if (may_show_secrets(seg, cwd, globs, log_dir)) return false;
  }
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

std::string always_key(const std::string& name, const json::Value& input, const std::string& cwd) {
  if (name == "write_file" || name == "edit_file")
    return ordinary_write(tool_path(ToolContext{cwd, nullptr}, name, input), cwd) ? name : "";
  if (name == "read_file") return "read_file=" + input["path"].as_str();  // it only asks for sensitive paths
  if (name == "process" || (name == "bash" && wants_terminal(input))) return "";  // typing is never remembered
  if (is_gx_wrapper(name)) {
    const std::string tool = gx_tool(name, input);
    if (tool.empty() || tool == "terminal_write") return "";  // typing is never remembered
    if (browser_control(tool)) return name + ":browser";
    if (tool.rfind("browser_", 0) == 0 || tool.rfind("desktop_", 0) == 0 || tool == "terminal_read") return name + ":" + tool;
    return name + "=" + input.dump();  // terminal_run, run_app and the like run commands
  }
  if (name != "bash") return name;
  const std::string& cmd = input["command"].as_str();
  if (cmd.find_first_not_of(" \t\r\n") == std::string::npos) return "";
  // Other programs' arguments can run code (`bash -c`, `npm test --script-shell`,
  // `go test -exec`) or do far more (`rm -rf`), so only the exact command is remembered.
  bool globs = false;
  std::vector<std::string> w = split_words(cmd);
  if (is_simple(cmd) && w.size() > 1 && w[0] == "git" && (w[1] == "add" || w[1] == "commit") && !has_hidden_words(cmd, globs))
    return "bash:git " + w[1];
  return "bash=" + cmd;
}

std::string always_label(const std::string& name, const json::Value& input, const std::string& cwd) {
  std::string key = always_key(name, input, cwd);
  if (key.empty()) return "";
  if (name == "read_file") return "reading this file";
  if (name == "write_file" || name == "edit_file") return name + " on ordinary files in this folder";
  if (is_gx_wrapper(name)) {
    const std::string tool = gx_tool(name, input);
    if (browser_control(tool)) return "opening pages, clicking and typing in the gx browser";
    return key.rfind(name + "=", 0) == 0 ? "this exact " + tool + " call" : "all " + tool + " calls";
  }
  if (name != "bash") return "all " + name + " calls";
  return key.rfind("bash:", 0) == 0 ? "`" + key.substr(5) + " …` commands" : "this exact command";
}

bool always_covers(const std::string& key, const std::string& name, const json::Value& input, const std::string& cwd) {
  return !key.empty() && key == always_key(name, input, cwd);
}

std::string tool_path(const ToolContext& ctx, const std::string& name, const json::Value& input) {
  if (name != "read_file" && name != "write_file" && name != "edit_file") return "";
  const std::string& p = input["path"].as_str();
  return p.empty() ? "" : resolve(ctx, p).string();
}

std::string tool_summary(const std::string& name, const json::Value& in) {
  if (name == "bash") return first_line(in["command"].as_str(), 160);
  if (name == "process") {
    const std::string& text = in["input"].as_str();
    return std::to_string(static_cast<long>(std::clamp(in["id"].as_num(), 0.0, 1e9))) +
           (in["stop"].as_bool() ? ": stop" : text.empty() ? "" : ": type " + visible(first_line(text)));
  }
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
  if (name == "mcp") {
    std::string s = in["action"].as_str();
    for (const char* key : {"tool", "server", "query"})
      if (!in[key].as_str().empty()) s += " " + in[key].as_str();
    return first_line(s, 120);
  }
  if (name == "task") {
    std::string s = in["title"].as_str();
    for (const Value& t : in["tasks"].items()) s += (s.empty() ? "" : " · ") + t["id"].as_str() + " (" + t["role"].as_str() + ")";
    return first_line(visible(s), 160);
  }
  return first_line(in.dump(), 120);
}

bool current_text(const std::string& abs_path, std::string& out) {
  std::string error;
  return read_all(abs_path, out, error);
}

std::vector<DiffLine> line_diff(const std::string& before, const std::string& after) {
  auto split = [](const std::string& s) {
    std::vector<std::string> v;
    for (size_t pos = 0; pos < s.size();) {
      size_t nl = s.find('\n', pos);
      if (nl == std::string::npos) nl = s.size();
      v.push_back(s.substr(pos, nl - pos));
      pos = nl + 1;
    }
    return v;
  };
  const std::vector<std::string> a = split(before), b = split(after);
  size_t pre = 0, suf = 0;
  while (pre < a.size() && pre < b.size() && a[pre] == b[pre]) ++pre;
  while (suf < a.size() - pre && suf < b.size() - pre && a[a.size() - 1 - suf] == b[b.size() - 1 - suf]) ++suf;

  constexpr size_t kContext = 3;
  std::vector<DiffLine> out;
  if (pre + suf < a.size() || pre + suf < b.size()) {
    for (size_t i = pre - std::min(pre, kContext); i < pre; ++i) out.push_back({' ', a[i]});
    for (size_t i = pre; i < a.size() - suf; ++i) out.push_back({'-', a[i]});
    for (size_t i = pre; i < b.size() - suf; ++i) out.push_back({'+', b[i]});
    for (size_t i = a.size() - suf; i < a.size() && i < a.size() - suf + kContext; ++i) out.push_back({' ', a[i]});
  }
  const bool nl_before = !before.empty() && before.back() == '\n', nl_after = !after.empty() && after.back() == '\n';
  if (!before.empty() && !after.empty() && nl_before != nl_after)
    out.push_back({'~', nl_after ? "(adds a newline at the end)" : "(removes the newline at the end)"});
  if (out.empty()) out.push_back({'~', "(no changes)"});
  return out;
}

std::vector<DiffLine> approval_details(const std::string& name, const Value& input, const std::string& cwd) {
  std::vector<DiffLine> out;
  if (name == "bash") {
    const std::string& cmd = input["command"].as_str();
    for (size_t pos = 0; pos <= cmd.size();) {
      size_t nl = cmd.find('\n', pos);
      if (nl == std::string::npos) nl = cmd.size();
      out.push_back({' ', (pos == 0 ? "$ " : "  ") + cmd.substr(pos, nl - pos)});
      pos = nl + 1;
    }
    if (wants_terminal(input)) out.push_back({'~', "(runs in a terminal; anything typed into it is approved separately)"});
    return out;
  }
  if (name == "process" && input["input"].is_string()) {
    const std::string& text = input["input"].as_str();
    for (size_t pos = 0; pos < text.size();) {
      const size_t nl = std::min(text.find('\n', pos), text.size());
      out.push_back({' ', (pos == 0 ? "> " : "  ") + text.substr(pos, nl - pos)});
      pos = nl + 1;
    }
    if (!text.empty() && text.back() != '\n' && text.back() != '\r') out.push_back({'~', "(without pressing Enter)"});
    return out;
  }
  const std::string path = tool_path(ToolContext{cwd, nullptr}, name, input);
  if (name != "read_file" && name != "write_file" && name != "edit_file") {
    out.push_back({' ', input.dump()});
    return out;
  }
  // Show where a symlink really leads.
  std::error_code ec;
  const std::string real = fs::weakly_canonical(path, ec).string();
  out.push_back({'~', path + (ec || real == path ? "" : " -> " + real)});
  if (name == "read_file") return out;

  std::vector<DiffLine> diff;
  if (name == "edit_file") {
    if (input["replace_all"].as_bool(false)) out.push_back({'~', "(replaces every occurrence)"});
    diff = line_diff(input["old_string"].as_str(), input["new_string"].as_str());
  } else {
    std::string old;
    const bool have_old = current_text(path, old);
    if (!have_old) out.push_back({'~', fs::exists(path, ec) ? "(replaces a file that can't be shown)" : "(new file)"});
    diff = line_diff(old, input["content"].as_str());
  }
  out.insert(out.end(), diff.begin(), diff.end());
  return out;
}

std::string clip_text(const std::string& s, size_t max) {
  if (s.size() <= max) return s;
  while (max > 0 && (static_cast<unsigned char>(s[max]) & 0xC0) == 0x80) --max;
  return s.substr(0, max);
}

std::string visible(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  char buf[16];
  for (size_t i = 0; i < s.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    auto at = [&](size_t k) { return i + k < s.size() ? static_cast<unsigned char>(s[i + k]) : 0u; };
    if ((c < 0x20 && c != '\n' && c != '\t' && !(c == '\r' && at(1) == '\n')) || c == 0x7f) {
      std::snprintf(buf, sizeof buf, "\\x%02x", c);
      out += buf;
      continue;
    }
    unsigned cp = 0;
    size_t len = 0;
    if (c == 0xC2 && (at(1) & 0xC0) == 0x80) cp = at(1), len = 2;
    else if (c == 0xD8 && at(1) == 0x9C) cp = 0x61C, len = 2;
    else if ((c & 0xF0) == 0xE0 && (at(1) & 0xC0) == 0x80 && (at(2) & 0xC0) == 0x80)
      cp = (c & 0x0Fu) << 12 | (at(1) & 0x3Fu) << 6 | (at(2) & 0x3Fu), len = 3;
    const bool hidden = (cp >= 0x80 && cp < 0xA0) || cp == 0xAD || cp == 0x61C ||
                        cp == 0x200B || cp == 0x200E || cp == 0x200F || (cp >= 0x2028 && cp <= 0x202E) ||
                        (cp >= 0x2060 && cp <= 0x206F) || cp == 0xFEFF;
    if (hidden) {
      std::snprintf(buf, sizeof buf, "\\u%04x", cp);
      out += buf;
      i += len - 1;
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

ToolResult run_tool(const std::string& name, const json::Value& input, const ToolContext& ctx) {
  if (!input.is_object()) return err("tool input must be a JSON object");
  try {
    if (name == "read_file") return read_file(input, ctx);
    if (name == "write_file") return write_file(input, ctx);
    if (name == "edit_file") return edit_file(input, ctx);
    if (name == "bash") {
      if (ctx.processes) return ctx.processes->run(input, ctx);
      Processes once;
      return once.run(input, ctx);
    }
    if (name == "process" && ctx.processes) return ctx.processes->control(input, ctx.cancel, ctx.stop_waiting);
  } catch (const std::exception& ex) {
    return err(std::string("tool failed: ") + ex.what());
  }
  return err("unknown tool: " + name);
}

}  // namespace ax
