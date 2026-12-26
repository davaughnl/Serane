// Reads `git status`, `--numstat` and unified diffs, all run from the repository's top folder.
#include "git_changes.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
  out.clear();
  char chunk[16384];
  ssize_t n = 0;
  while (out.size() < size && (n = ::read(fd, chunk, std::min(sizeof chunk, size - out.size()))) > 0)
    out.append(chunk, static_cast<size_t>(n));
  ::close(fd);
  return true;
}

// Up to `limit` bytes of a file in the repository. For a symlink at its end, where it points instead.
struct Head {
  std::string body;
  bool link = false;
};

std::optional<Head> read_head(const std::string& path, size_t limit) {
  struct stat st;
  if (lstat(path.c_str(), &st) != 0) return std::nullopt;
  Head head;
  head.link = S_ISLNK(st.st_mode);
  const bool read = head.link ? read_link(path, head.body)
                              : S_ISREG(st.st_mode) &&
                                    read_start(path, std::min<size_t>(limit, static_cast<size_t>(st.st_size)), head.body);
  if (!read) return std::nullopt;
  return head;
}

bool is_binary(const std::string& body) { return body.find('\0') != std::string::npos; }

void count_untracked(const std::string& top, ChangedFile& f) {
  const std::optional<Head> head = read_head(top + "/" + f.path, kMaxUntrackedBytes);
  if (!head || is_binary(head->body)) return;  // unknown
  const std::string& body = head->body;
  const bool open_end = !body.empty() && body.back() != '\n';
  f.added = static_cast<int>(std::count(body.begin(), body.end(), '\n') + open_end);
  f.removed = 0;
}

// Takes what is before the first `separator` off the front of `rest`, and the separator.
std::string_view take(std::string_view& rest, char separator) {
  const size_t end = std::min(rest.find(separator), rest.size());
  const std::string_view piece = rest.substr(0, end);
  rest.remove_prefix(std::min(end + 1, rest.size()));
  return piece;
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

// git prints "-" for a binary file.
int line_total(std::string_view n) { return n == "-" ? -1 : std::atoi(std::string(n).c_str()); }

// What a line inside a hunk shows; other kinds of line show nothing.
std::optional<DiffLine> hunk_line(std::string_view line) {
  if (line.empty()) return DiffLine{' ', ""};
  const char kind = line.front();
  if (kind == '+' || kind == '-' || kind == ' ') return DiffLine{kind, std::string(line.substr(1))};
  if (kind == '\\') return DiffLine{'~', std::string(line.substr(2))};
  return std::nullopt;
}

// The "@@ -a,b +c,d @@" of a hunk's first line, without what follows it.
std::string hunk_range(std::string_view line) {
  const size_t close = line.find("@@", 2);
  return std::string(close == std::string_view::npos ? line : line.substr(0, close + 2));
}

FileDiff with_note(FileDiff diff, std::string text) {
  diff.lines.push_back({'~', std::move(text)});
  return diff;
}

// An untracked file has nothing to compare with: all of it is shown as added.
FileDiff new_file_diff(const std::string& top, const std::string& path) {
  FileDiff diff{.path = path};
  const std::optional<Head> head = read_head(top + "/" + path, kMaxUntrackedBytes);
  if (!head) return with_note(std::move(diff), "can't read this file");
  if (head->link) return with_note(std::move(diff), "a symlink to " + head->body);
  if (is_binary(head->body)) {
    diff.binary = true;
    return diff;
  }
  diff = with_note(std::move(diff), "new file");
  std::string_view rest = head->body;
  while (!rest.empty() && diff.lines.size() < kMaxDiffLines) diff.lines.push_back({'+', std::string(take(rest, '\n'))});
  diff.cut = !rest.empty();
  return diff;
}

// Line totals for the files git status named.
void add_counts(const std::string& top, const std::atomic<bool>* stop, GitChanges& g) {
  const ProcResult num = git(top, {"diff", base_of(top, stop), "-M", "--numstat", "-z", "--no-ext-diff", "--no-textconv"}, stop);
  if (ok(num)) apply_numstat(num.output, g.files);
  for (ChangedFile& f : g.files) {
    if (stop && stop->load()) return;
    if (f.status == '?') count_untracked(top, f);
    g.added += std::max(0, f.added);
    g.removed += std::max(0, f.removed);
  }
}

}  // namespace

std::vector<ChangedFile> parse_porcelain(const std::string& z, std::string& branch) {
  std::vector<ChangedFile> out;
  std::string_view rest = z;
  while (!rest.empty()) {
    const std::string_view entry = take(rest, '\0');
    if (entry.starts_with("## ")) {
      branch = branch_name(entry.substr(3));
      continue;
    }
    if (entry.size() < 4 || entry[2] != ' ' || entry[0] == '!') continue;  // '!': ignored
    const char x = entry[0], y = entry[1];
    ChangedFile file{.path = std::string(entry.substr(3)), .status = status_of(x, y), .staged = x != ' ' && x != '?'};
    if ((x == 'R' || x == 'C') && !rest.empty()) file.from = take(rest, '\0');  // with -z, the old path follows
    out.push_back(std::move(file));
  }
  std::ranges::stable_sort(out, {}, &ChangedFile::path);
  return out;
}

// Records are "added\tremoved\tpath". A rename's path is empty, and the old path and the new one follow.
void apply_numstat(const std::string& z, std::vector<ChangedFile>& files) {
  std::string_view rest = z;
  while (!rest.empty()) {
    const std::string_view record = take(rest, '\0');
    const size_t first = record.find('\t');
    if (first == std::string_view::npos) continue;
    const size_t second = record.find('\t', first + 1);
    if (second == std::string_view::npos) continue;
    std::string_view path = record.substr(second + 1);
    if (path.empty()) {
      take(rest, '\0');
      if (rest.empty()) return;
      path = take(rest, '\0');
    }
    for (ChangedFile& file : files) {
      if (file.path != path) continue;
      file.added = line_total(record.substr(0, first));
      file.removed = line_total(record.substr(first + 1, second - first - 1));
    }
  }
}

FileDiff parse_unified(const std::string& path, const std::string& out, size_t max_lines) {
  FileDiff diff{.path = path};
  std::string_view rest = out;
  bool in_hunk = false;  // outside one is the header: diff --git, index, ---, +++
  while (!rest.empty()) {
    const std::string_view line = take(rest, '\n');
    if (line.starts_with("Binary files ") || line.starts_with("GIT binary patch")) diff.binary = true;
    if (line.starts_with("@@")) {
      in_hunk = true;
      diff.lines.push_back({'~', hunk_range(line)});
    } else if (!in_hunk) {
      continue;
    } else if (line.starts_with("diff --git ")) {
      in_hunk = false;
    } else if (std::optional<DiffLine> shown = hunk_line(line)) {
      diff.lines.push_back(std::move(*shown));
    }
    if (diff.lines.size() >= max_lines) {
      diff.cut = !rest.empty();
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
  if (!g.files.empty()) add_counts(top, stop, g);
  return g;
}

FileDiff read_file_diff(const std::string& cwd, const ChangedFile& file, const std::atomic<bool>* stop) {
  FileDiff diff{.path = file.path};
  const std::string top = top_of(cwd, stop);
  if (top.empty()) return diff;
  if (file.status == '?') return new_file_diff(top, file.path);
  std::vector<std::string> args{"diff", base_of(top, stop), "-M", "--no-ext-diff", "--no-textconv", "-U3", "--"};
  if (!file.from.empty()) args.push_back(file.from);
  args.push_back(file.path);
  const ProcResult result = git(top, std::move(args), stop);
  if (!ok(result)) return with_note(std::move(diff), "git diff failed");
  diff = parse_unified(file.path, result.output, kMaxDiffLines);
  if (result.dropped) diff.cut = true;
  if (!diff.lines.empty() || diff.binary) return diff;
  return with_note(std::move(diff), file.status == 'R' ? "renamed, with no other changes" : "no changes in its text");
}

}  // namespace ax
