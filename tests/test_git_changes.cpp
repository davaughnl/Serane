// Reading git changes for the review panel: parsing git's output, and a real repository.
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "git_changes.hpp"
#include "loader.hpp"

using namespace ax;
using namespace std::string_literals;

namespace {

int failures = 0;

void expect(bool ok, const char* what, int line) {
  if (ok) return;
  std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, line, what);
  ++failures;
}
#define CHECK(c) expect((c), #c, __LINE__)

void porcelain() {
  struct Row {
    const char* path;
    char status;
    bool staged;
    const char* from;
  };
  // Sorted by path; the ignored entry is left out.
  const std::vector<Row> rows = {{"both.c", 'U', true, ""},
                                 {"gone.h", 'D', true, ""},
                                 {"new.txt", 'R', true, "old.txt"},
                                 {"notes.md", '?', false, ""},
                                 {"src/a.cpp", 'M', false, ""}};
  std::string branch;
  const auto files = parse_porcelain(
      "## main...origin/main [ahead 1]\0 M src/a.cpp\0R  new.txt\0old.txt\0?? notes.md\0D  gone.h\0UU both.c\0!! build/x\0"s,
      branch);
  CHECK(branch == "main");
  CHECK(files.size() == rows.size());
  for (size_t i = 0; i < std::min(files.size(), rows.size()); ++i) {
    CHECK(files[i].path == rows[i].path && files[i].from == rows[i].from);
    CHECK(files[i].status == rows[i].status && files[i].staged == rows[i].staged);
  }
  for (const auto& [head, name] : {std::pair{"## No commits yet on trunk\0"s, ""s + "trunk"},
                                   std::pair{"## HEAD (no branch)\0"s, ""s}}) {
    parse_porcelain(head, branch);
    CHECK(branch == name);
  }
}

void numstat() {
  std::vector<ChangedFile> files(3);
  files[0].path = "a.txt", files[1].path = "new.txt", files[2].path = "pic.png";
  apply_numstat("3\t1\ta.txt\0" "2\t0\t\0old.txt\0new.txt\0" "-\t-\tpic.png\0"s, files);
  const std::vector<std::pair<int, int>> counts = {{3, 1}, {2, 0}, {-1, -1}};
  for (size_t i = 0; i < counts.size(); ++i)
    CHECK(files[i].added == counts[i].first && files[i].removed == counts[i].second);
}

void unified() {
  const std::string out =
      "diff --git a/f b/f\nindex 1..2 100644\n--- a/f\n+++ b/f\n@@ -1,3 +1,3 @@ int main\n a\n-b\n+c\n d\n\\ No newline at end of file\n";
  const std::vector<std::pair<char, std::string>> lines = {
      {'~', "@@ -1,3 +1,3 @@"}, {' ', "a"}, {'-', "b"}, {'+', "c"}, {' ', "d"}, {'~', "No newline at end of file"}};
  const FileDiff whole = parse_unified("f", out, 100);
  CHECK(whole.lines.size() == lines.size());
  for (size_t i = 0; i < std::min(whole.lines.size(), lines.size()); ++i)
    CHECK(whole.lines[i].kind == lines[i].first && whole.lines[i].text == lines[i].second);
  const FileDiff clipped = parse_unified("f", out, 3);
  CHECK(!clipped.lines.empty() && clipped.cut);
  CHECK(parse_unified("p", "diff --git a/p b/p\nBinary files a/p and b/p differ\n", 10).binary);
}

// A throwaway repository under /tmp, removed with this.
class Repo {
 public:
  Repo() {
    char pattern[] = "/tmp/serane-git-XXXXXX";
    if (const char* made = mkdtemp(pattern)) path_ = made;
  }
  ~Repo() {
    if (ok()) CHECK(std::system(("rm -rf " + path_).c_str()) == 0);
  }
  bool ok() const { return !path_.empty(); }
  const std::string& path() const { return path_; }
  void write(const std::string& name, const std::string& text) { std::ofstream(path_ + "/" + name) << text; }
  bool git(const std::string& args) {
    return std::system(("git -C " + path_ + " -c user.email=t@t -c user.name=t " + args).c_str()) == 0;
  }

 private:
  std::string path_;
};

bool has_line(const FileDiff& diff, char kind, const std::string& text) {
  return std::any_of(diff.lines.begin(), diff.lines.end(),
                     [&](const DiffLine& l) { return l.kind == kind && l.text == text; });
}

void check_changes(const std::string& dir) {
  const GitChanges changes = read_git_changes(dir);
  CHECK(changes.repo && changes.branch == "main");
  CHECK(changes.added == 4 && changes.removed == 2);
  CHECK(changes.files.size() == 3);
  if (changes.files.size() != 3) return;
  const ChangedFile &a = changes.files[0], &gone = changes.files[1], &fresh = changes.files[2];
  CHECK(a.path == "a.txt" && a.added == 2 && a.removed == 1);
  CHECK(gone.path == "gone.txt" && gone.status == 'D' && gone.removed == 1);
  CHECK(fresh.path == "new.txt" && fresh.status == '?' && fresh.added == 2);
  CHECK(has_line(read_file_diff(dir, a), '+', "four"));
  const FileDiff added = read_file_diff(dir, fresh);
  CHECK(added.lines.size() == 3 && added.lines[1].kind == '+' && added.lines[2].text == "world");
}

void real_repository() {
  Repo repo;
  if (!repo.ok()) return;
  CHECK(repo.git("init -q -b main"));
  repo.write("a.txt", "one\ntwo\nthree\n");
  repo.write("gone.txt", "x\n");
  CHECK(repo.git("add -A"));
  CHECK(repo.git("commit -qm first"));
  repo.write("a.txt", "one\n2\nthree\nfour\n");
  repo.write("new.txt", "hello\nworld\n");
  CHECK(unlink((repo.path() + "/gone.txt").c_str()) == 0);
  check_changes(repo.path());

  // From a folder inside it, paths are still from the top.
  CHECK(std::system(("mkdir -p " + repo.path() + "/sub").c_str()) == 0);
  CHECK(read_git_changes(repo.path() + "/sub").files.size() == 3);
  CHECK(!read_git_changes("/").repo);
}

void loader() {
  std::atomic<int> ready{0};
  {
    Loader<int> loader([&] { ++ready; });
    CHECK(!loader.value());
    for (const int value : {7, 8}) {
      loader.load([value](const std::atomic<bool>&) { return value; });
      for (int i = 0; i < 200 && loader.busy(); ++i) usleep(5000);
      CHECK(loader.value() && *loader.value() == value);
    }
  }
  CHECK(ready == 2);
}

}  // namespace

int main() {
  porcelain();
  numstat();
  unified();
  real_repository();
  loader();
  if (failures) std::fprintf(stderr, "%d failed\n", failures);
  else std::puts("git changes: all passed");
  return failures ? 1 : 0;
}
