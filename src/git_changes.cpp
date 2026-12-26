// Reads `git status`, `--numstat` and unified diffs, all run from the repository's top folder.
#include "git_changes.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <string_view>

#include "run_process.hpp"
#include "shell_policy.hpp"
#include "util.hpp"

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

// The repository's top folder: git names paths from there.
std::string top_of(const std::string& cwd, const std::atomic<bool>* stop) {
  ProcResult r = git(cwd, {"rev-parse", "--show-toplevel"}, stop);
  return ok(r) ? r.output.substr(0, r.output.find_last_not_of("\r\n") + 1) : "";
}

std::string base_of(const std::string& top, const std::atomic<bool>* stop) {
  return ok(git(top, {"rev-parse", "--verify", "--quiet", "HEAD"}, stop)) ? "HEAD" : kEmptyTree;
}

bool read_link(const std::string& path, std::string& out) {
  char target[1024];
  const ssize_t n = readlink(path.c_str(), target, sizeof target);
  if (n < 0) return false;
  out.assign(target, static_cast<size_t>(n));
  return true;
}

// Up to `size` bytes from the start of a file.
bool read_start(const std::string& path, size_t size, std::string& out) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  out.resize(size);
  size_t got = 0;
  while (got < size) {
    const ssize_t n = ::read(fd, out.data() + got, size - got);
    if (n <= 0) break;
    got += static_cast<size_t>(n);
  }
  ::close(fd);
  out.resize(got);
  return true;
}

// Up to `limit` bytes of a file in the repository, not following a symlink at its end.
bool read_head(const std::string& path, size_t limit, std::string& out, bool& link) {
  struct stat st;
  link = false;
  if (lstat(path.c_str(), &st) != 0) return false;
  if (S_ISLNK(st.st_mode)) return link = read_link(path, out);
  return S_ISREG(st.st_mode) && read_start(path, std::min<size_t>(limit, static_cast<size_t>(st.st_size)), out);
}

bool is_binary(const std::string& body) { return body.find('\0') != std::string::npos; }

void count_untracked(const std::string& top, ChangedFile& f) {
  std::string body;
  bool link = false;
  if (!read_head(top + "/" + f.path, kMaxUntrackedBytes, body, link) || is_binary(body)) return;  // unknown
  const bool open_end = !body.empty() && body.back() != '\n';
  f.added = static_cast<int>(std::count(body.begin(), body.end(), '\n') + open_end);
  f.removed = 0;
}

// The pieces of `text` between separators, without an empty one at the end.
std::vector<std::string> split(const std::string& text, char separator) {
  std::vector<std::string> out;
  for (size_t at = 0, end = 0; at < text.size(); at = end + 1) {
    end = std::min(text.find(separator, at), text.size());
    out.push_back(text.substr(at, end - at));
  }
  return out;
}

// The branch named by porcelain's "## " line, or "" when detached.
std::string branch_name(std::string_view head) {
  for (std::string_view prefix : {"No commits yet on ", "Initial commit on "})
    if (head.starts_with(prefix)) head.remove_prefix(prefix.size());
  if (head.starts_with("HEAD (")) return "";
  head = head.substr(0, head.find("..."));
  return std::string(head.substr(0, head.find(' ')));
}

// The single status letter for porcelain's two (index, work tree).
char status_of(char x, char y) {
  if (x == '?') return '?';
  if (x == 'U' || y == 'U' || (x == y && (x == 'A' || x == 'D'))) return 'U';
  if (x == 'R' || x == 'C') return 'R';
  if (x == 'D' || y == 'D') return 'D';
  return x == 'A' ? 'A' : 'M';
}

// One "added\tremoved\tpath" record of --numstat. For a rename the path is empty.
struct Numstat {
  std::string added, removed, path;
};

bool parse_counts(const std::string& record, Numstat& out) {
  const size_t first = record.find('\t');
  const size_t second = first == std::string::npos ? first : record.find('\t', first + 1);
  if (second == std::string::npos) return false;
  out = {record.substr(0, first), record.substr(first + 1, second - first - 1), record.substr(second + 1)};
  return true;
}

// git prints "-" for a binary file.
int line_total(const std::string& n) { return n == "-" ? -1 : std::atoi(n.c_str()); }

// Adds what one line of a hunk shows; other kinds of line show nothing.
void add_hunk_line(const std::string& line, FileDiff& diff) {
  if (line.empty()) diff.lines.push_back({' ', ""});
  else if (line[0] == '+' || line[0] == '-' || line[0] == ' ') diff.lines.push_back({line[0], line.substr(1)});
  else if (line[0] == '\\') diff.lines.push_back({'~', line.substr(2)});
}

// An untracked file has nothing to compare with: all of it is shown as added.
FileDiff new_file_diff(const std::string& top, const std::string& path) {
  FileDiff diff{.path = path};
  const auto note = [&diff](std::string text) {
    diff.lines.push_back({'~', std::move(text)});
    return diff;
  };
  std::string body;
  bool link = false;
  if (!read_head(top + "/" + path, kMaxUntrackedBytes, body, link)) return note("can't read this file");
  if (link) return note("a symlink to " + body);
  if (is_binary(body)) {
    diff.binary = true;
    return diff;
  }
  note("new file");
  size_t at = 0;
  for (size_t end = 0; at < body.size() && diff.lines.size() < kMaxDiffLines; at = end + 1) {
    end = std::min(body.find('\n', at), body.size());
    diff.lines.push_back({'+', body.substr(at, end - at)});
  }
  diff.cut = at < body.size();
  return diff;
}

}  // namespace

std::vector<ChangedFile> parse_porcelain(const std::string& z, std::string& branch) {
  std::vector<ChangedFile> out;
  const std::vector<std::string> fields = split(z, '\0');
  for (size_t i = 0; i < fields.size(); ++i) {
    const std::string& entry = fields[i];
    if (entry.starts_with("## ")) {
      branch = branch_name(std::string_view(entry).substr(3));
      continue;
    }
    if (entry.size() < 4 || entry[2] != ' ' || entry[0] == '!') continue;  // '!': ignored
    const char x = entry[0], y = entry[1];
    ChangedFile file{.path = entry.substr(3), .status = status_of(x, y), .staged = x != ' ' && x != '?'};
    if ((x == 'R' || x == 'C') && i + 1 < fields.size()) file.from = fields[++i];  // with -z, the old path follows
    out.push_back(std::move(file));
  }
  std::stable_sort(out.begin(), out.end(), [](const ChangedFile& a, const ChangedFile& b) { return a.path < b.path; });
  return out;
}

void apply_numstat(const std::string& z, std::vector<ChangedFile>& files) {
  const std::vector<std::string> fields = split(z, '\0');
  for (size_t i = 0; i < fields.size(); ++i) {
    // A rename's record is followed by the old path and the new one.
    Numstat stat;
    if (!parse_counts(fields[i], stat)) continue;
    if (stat.path.empty()) {
      if (i + 2 >= fields.size()) break;
      stat.path = fields[i += 2];
    }
    for (ChangedFile& file : files) {
      if (file.path != stat.path) continue;
      file.added = line_total(stat.added);
      file.removed = line_total(stat.removed);
    }
  }
}

FileDiff parse_unified(const std::string& path, const std::string& out, size_t max_lines) {
  FileDiff diff{.path = path};
  bool in_hunk = false;
  for (size_t at = 0, end = 0; at < out.size();) {
    end = std::min(out.find('\n', at), out.size());
    const std::string line = out.substr(at, end - at);
    at = end + 1;
    if (line.starts_with("Binary files ") || line.starts_with("GIT binary patch")) diff.binary = true;
    if (line.starts_with("@@")) {
      in_hunk = true;
      const size_t close = line.find("@@", 2);
      diff.lines.push_back({'~', close == std::string::npos ? line : line.substr(0, close + 2)});
    } else if (!in_hunk) {
      continue;  // the header: diff --git, index, ---, +++
    } else if (line.starts_with("diff --git ")) {
      in_hunk = false;
    } else {
      add_hunk_line(line, diff);
    }
    if (diff.lines.size() >= max_lines) {
      diff.cut = at < out.size();
      break;
    }
  }
  while (!diff.lines.empty() && diff.lines.back().kind == ' ' && diff.lines.back().text.empty()) diff.lines.pop_back();
  return diff;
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
  FileDiff diff{.path = file.path};
  const std::string top = top_of(cwd, stop);
  if (top.empty()) return diff;
  if (file.status == '?') return new_file_diff(top, file.path);
  const auto note = [&diff](std::string text) {
    diff.lines.push_back({'~', std::move(text)});
    return diff;
  };
  std::vector<std::string> args{"diff", base_of(top, stop), "-M", "--no-ext-diff", "--no-textconv", "-U3", "--"};
  if (!file.from.empty()) args.push_back(file.from);
  args.push_back(file.path);
  const ProcResult result = git(top, std::move(args), stop);
  if (!ok(result)) return note("git diff failed");
  diff = parse_unified(file.path, result.output, kMaxDiffLines);
  if (result.dropped) diff.cut = true;
  if (diff.lines.empty() && !diff.binary) return note(file.status == 'R' ? "renamed, with no other changes" : "no changes in its text");
  return diff;
}

}  // namespace ax
