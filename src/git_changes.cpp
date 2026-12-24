#include "git_changes.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>

#include "run_process.hpp"
#include "shell_policy.hpp"

namespace ax {

namespace {
constexpr long kTimeoutMs = 8000;
constexpr size_t kMaxDiffLines = 4000;
constexpr size_t kMaxUntrackedBytes = 1 << 20;  // read to count or show a new file
constexpr const char* kEmptyTree = "4b825dc642cb6eb9a060e54bf8d69288fbee4904";

ProcResult git(const std::string& dir, std::vector<std::string> args, const std::atomic<bool>* stop) {
  std::vector<std::string> argv{"git", "--no-optional-locks", "-C", dir, "-c", "core.quotepath=off", "-c", "color.ui=false"};
  argv.insert(argv.end(), args.begin(), args.end());
  return run_process(argv, dir, kTimeoutMs, stop, git_safe_env());
}

bool ok(const ProcResult& r) { return r.spawn_error.empty() && r.code == 0 && !r.timed_out && !r.interrupted; }

std::string trim_newline(std::string s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
  return s;
}

// The repository's top folder: git names paths from there.
std::string top_of(const std::string& cwd, const std::atomic<bool>* stop) {
  ProcResult r = git(cwd, {"rev-parse", "--show-toplevel"}, stop);
  return ok(r) ? trim_newline(r.output) : "";
}

std::string base_of(const std::string& top, const std::atomic<bool>* stop) {
  return ok(git(top, {"rev-parse", "--verify", "--quiet", "HEAD"}, stop)) ? "HEAD" : kEmptyTree;
}

// Up to `limit` bytes of a file in the repository, not following a symlink at its end.
bool read_head(const std::string& path, size_t limit, std::string& out, bool& link) {
  struct stat st;
  link = false;
  if (lstat(path.c_str(), &st) != 0) return false;
  if (S_ISLNK(st.st_mode)) {
    char target[1024];
    const ssize_t n = readlink(path.c_str(), target, sizeof target);
    if (n < 0) return false;
    out.assign(target, static_cast<size_t>(n));
    link = true;
    return true;
  }
  if (!S_ISREG(st.st_mode)) return false;
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  out.resize(std::min<size_t>(limit, static_cast<size_t>(st.st_size)));
  size_t got = 0;
  while (got < out.size()) {
    const ssize_t n = ::read(fd, out.data() + got, out.size() - got);
    if (n <= 0) break;
    got += static_cast<size_t>(n);
  }
  ::close(fd);
  out.resize(got);
  return true;
}

void count_untracked(const std::string& top, ChangedFile& f) {
  std::string body;
  bool link = false;
  if (!read_head(top + "/" + f.path, kMaxUntrackedBytes, body, link)) return;
  if (body.find('\0') != std::string::npos) return;  // binary: unknown
  f.added = static_cast<int>(std::count(body.begin(), body.end(), '\n') + (!body.empty() && body.back() != '\n'));
  f.removed = 0;
}

// Splits at NULs, dropping a trailing empty piece.
std::vector<std::string> fields(const std::string& z) {
  std::vector<std::string> out;
  size_t at = 0;
  while (at < z.size()) {
    const size_t end = z.find('\0', at);
    out.push_back(z.substr(at, end == std::string::npos ? std::string::npos : end - at));
    if (end == std::string::npos) break;
    at = end + 1;
  }
  return out;
}
}  // namespace

std::vector<ChangedFile> parse_porcelain(const std::string& z, std::string& branch) {
  std::vector<ChangedFile> out;
  const std::vector<std::string> f = fields(z);
  for (size_t i = 0; i < f.size(); ++i) {
    const std::string& e = f[i];
    if (e.rfind("## ", 0) == 0) {
      std::string b = e.substr(3);
      if (b.rfind("No commits yet on ", 0) == 0) b = b.substr(18);
      else if (b.rfind("Initial commit on ", 0) == 0) b = b.substr(18);
      if (b.rfind("HEAD (", 0) == 0) b.clear();
      branch = b.substr(0, b.find("..."));
      if (const size_t sp = branch.find(' '); sp != std::string::npos) branch.resize(sp);
      continue;
    }
    if (e.size() < 4 || e[2] != ' ') continue;
    const char x = e[0], y = e[1];
    if (x == '!') continue;  // ignored
    ChangedFile c;
    c.path = e.substr(3);
    if (x == '?') c.status = '?';
    else if (x == 'U' || y == 'U' || (x == 'A' && y == 'A') || (x == 'D' && y == 'D')) c.status = 'U';
    else if (x == 'R' || x == 'C') c.status = 'R';
    else if (x == 'D' || y == 'D') c.status = 'D';
    else if (x == 'A') c.status = 'A';
    else c.status = 'M';
    c.staged = x != ' ' && x != '?';
    if ((x == 'R' || x == 'C') && i + 1 < f.size()) c.from = f[++i];  // with -z, the old path follows
    out.push_back(std::move(c));
  }
  std::stable_sort(out.begin(), out.end(), [](const ChangedFile& a, const ChangedFile& b) { return a.path < b.path; });
  return out;
}

void apply_numstat(const std::string& z, std::vector<ChangedFile>& files) {
  const std::vector<std::string> f = fields(z);
  for (size_t i = 0; i < f.size(); ++i) {
    // "added\tremoved\tpath", or for a rename "added\tremoved\t" followed by the old path and the new one.
    const std::string& counts = f[i];
    const size_t t1 = counts.find('\t'), t2 = t1 == std::string::npos ? t1 : counts.find('\t', t1 + 1);
    if (t2 == std::string::npos) continue;
    std::string path = counts.substr(t2 + 1);
    if (path.empty()) {
      if (i + 2 >= f.size()) break;
      path = f[i + 2];
      i += 2;
    }
    const std::string added = counts.substr(0, t1), removed = counts.substr(t1 + 1, t2 - t1 - 1);
    for (ChangedFile& c : files)
      if (c.path == path) {
        c.added = added == "-" ? -1 : std::atoi(added.c_str());
        c.removed = removed == "-" ? -1 : std::atoi(removed.c_str());
      }
  }
}

FileDiff parse_unified(const std::string& path, const std::string& out, size_t max_lines) {
  FileDiff d;
  d.path = path;
  bool in_hunk = false;
  size_t at = 0;
  while (at < out.size()) {
    size_t end = out.find('\n', at);
    if (end == std::string::npos) end = out.size();
    const std::string line = out.substr(at, end - at);
    at = end + 1;
    if (line.rfind("Binary files ", 0) == 0 || line.rfind("GIT binary patch", 0) == 0) d.binary = true;
    if (line.rfind("@@", 0) == 0) {
      in_hunk = true;
      const size_t close = line.find("@@", 2);
      d.lines.push_back({'~', close == std::string::npos ? line : line.substr(0, close + 2)});
    } else if (!in_hunk) {
      continue;  // the header: diff --git, index, ---, +++
    } else if (line.rfind("diff --git ", 0) == 0) {
      in_hunk = false;
    } else if (!line.empty() && (line[0] == '+' || line[0] == '-' || line[0] == ' ')) {
      d.lines.push_back({line[0], line.substr(1)});
    } else if (!line.empty() && line[0] == '\\') {
      d.lines.push_back({'~', line.substr(2)});
    } else if (line.empty() && at <= out.size()) {
      d.lines.push_back({' ', ""});
    }
    if (d.lines.size() >= max_lines) {
      d.cut = at < out.size();
      break;
    }
  }
  while (!d.lines.empty() && d.lines.back().kind == ' ' && d.lines.back().text.empty()) d.lines.pop_back();
  return d;
}

GitChanges read_git_changes(const std::string& cwd, const std::atomic<bool>* stop) {
  GitChanges g;
  const std::string top = top_of(cwd, stop);
  if (top.empty()) {
    g.error = "not a git repository";
    return g;
  }
  ProcResult st = git(top, {"status", "--porcelain=v1", "-z", "-b", "--untracked-files=all"}, stop);
  if (!ok(st)) {
    g.error = st.timed_out ? "git status took too long" : "git status failed";
    return g;
  }
  g.repo = true;
  g.files = parse_porcelain(st.output, g.branch);
  if (g.files.empty()) return g;
  ProcResult num = git(top, {"diff", base_of(top, stop), "-M", "--numstat", "-z", "--no-ext-diff", "--no-textconv"}, stop);
  if (ok(num)) apply_numstat(num.output, g.files);
  for (ChangedFile& f : g.files) {
    if (stop && stop->load()) break;
    if (f.status == '?') count_untracked(top, f);
    g.added += std::max(0, f.added);
    g.removed += std::max(0, f.removed);
  }
  return g;
}

FileDiff read_file_diff(const std::string& cwd, const ChangedFile& file, const std::atomic<bool>* stop) {
  FileDiff d;
  d.path = file.path;
  const std::string top = top_of(cwd, stop);
  if (top.empty()) return d;
  if (file.status == '?') {
    std::string body;
    bool link = false;
    if (!read_head(top + "/" + file.path, kMaxUntrackedBytes, body, link)) {
      d.lines.push_back({'~', "can't read this file"});
      return d;
    }
    if (link) return d.lines.push_back({'~', "a symlink to " + body}), d;
    if (body.find('\0') != std::string::npos) return d.binary = true, d;
    d.lines.push_back({'~', "new file"});
    size_t at = 0;
    while (at < body.size() && d.lines.size() < kMaxDiffLines) {
      size_t end = body.find('\n', at);
      if (end == std::string::npos) end = body.size();
      d.lines.push_back({'+', body.substr(at, end - at)});
      at = end + 1;
    }
    d.cut = at < body.size();
    return d;
  }
  std::vector<std::string> args{"diff", base_of(top, stop), "-M", "--no-ext-diff", "--no-textconv", "-U3", "--"};
  if (!file.from.empty()) args.push_back(file.from);
  args.push_back(file.path);
  ProcResult r = git(top, std::move(args), stop);
  if (!ok(r)) {
    d.lines.push_back({'~', "git diff failed"});
    return d;
  }
  d = parse_unified(file.path, r.output, kMaxDiffLines);
  if (r.dropped) d.cut = true;
  if (d.lines.empty() && !d.binary) d.lines.push_back({'~', file.status == 'R' ? "renamed, with no other changes" : "no changes in its text"});
  return d;
}

}  // namespace ax
