// Reading git changes for the review panel: parsing git's output, and a real repository.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <unistd.h>

#include "git_changes.hpp"
#include "loader.hpp"

using namespace ax;

namespace {
int failures = 0;
#define CHECK(c)                                                          \
  do {                                                                    \
    if (!(c)) {                                                           \
      std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); \
      ++failures;                                                         \
    }                                                                     \
  } while (0)

using namespace std::string_literals;

void porcelain() {
  std::string branch;
  const std::string z = "## main...origin/main [ahead 1]\0 M src/a.cpp\0R  new.txt\0old.txt\0?? notes.md\0D  gone.h\0UU both.c\0!! build/x\0"s;
  const auto files = parse_porcelain(z, branch);
  CHECK(branch == "main");
  CHECK(files.size() == 5);  // the ignored one is left out
  CHECK(files[0].path == "both.c" && files[0].status == 'U');
  CHECK(files[1].path == "gone.h" && files[1].status == 'D' && files[1].staged);
  CHECK(files[2].path == "new.txt" && files[2].status == 'R' && files[2].from == "old.txt");
  CHECK(files[3].path == "notes.md" && files[3].status == '?' && !files[3].staged);
  CHECK(files[4].path == "src/a.cpp" && files[4].status == 'M' && !files[4].staged);
  parse_porcelain("## No commits yet on trunk\0"s, branch);
  CHECK(branch == "trunk");
  parse_porcelain("## HEAD (no branch)\0"s, branch);
  CHECK(branch.empty());
}

void numstat() {
  std::vector<ChangedFile> files(3);
  files[0].path = "a.txt", files[1].path = "new.txt", files[2].path = "pic.png";
  apply_numstat("3\t1\ta.txt\0" "2\t0\t\0old.txt\0new.txt\0" "-\t-\tpic.png\0"s, files);
  CHECK(files[0].added == 3 && files[0].removed == 1);
  CHECK(files[1].added == 2 && files[1].removed == 0);
  CHECK(files[2].added == -1 && files[2].removed == -1);
}

void unified() {
  const std::string out =
      "diff --git a/f b/f\nindex 1..2 100644\n--- a/f\n+++ b/f\n@@ -1,3 +1,3 @@ int main\n a\n-b\n+c\n d\n\\ No newline at end of file\n";
  FileDiff d = parse_unified("f", out, 100);
  CHECK(d.lines.size() == 6);
  CHECK(d.lines[0].kind == '~' && d.lines[0].text == "@@ -1,3 +1,3 @@");
  CHECK(d.lines[2].kind == '-' && d.lines[2].text == "b");
  CHECK(d.lines[3].kind == '+' && d.lines[3].text == "c");
  CHECK(d.lines[5].kind == '~');
  CHECK(!parse_unified("f", out, 3).lines.empty() && parse_unified("f", out, 3).cut);
  CHECK(parse_unified("p", "diff --git a/p b/p\nBinary files a/p and b/p differ\n", 10).binary);
}

void write(const std::string& path, const std::string& text) { std::ofstream(path) << text; }

void real_repository() {
  char tmpl[] = "/tmp/pikachu-git-XXXXXX";
  const char* dir = mkdtemp(tmpl);
  if (!dir) return;
  const std::string d = dir;
  const std::string git = "git -C " + d + " -c user.email=t@t -c user.name=t ";
  CHECK(std::system((git + "init -q -b main").c_str()) == 0);
  write(d + "/a.txt", "one\ntwo\nthree\n");
  write(d + "/gone.txt", "x\n");
  CHECK(std::system((git + "add -A && " + git + "commit -qm first").c_str()) == 0);
  write(d + "/a.txt", "one\n2\nthree\nfour\n");
  write(d + "/new.txt", "hello\nworld\n");
  CHECK(unlink((d + "/gone.txt").c_str()) == 0);

  const GitChanges g = read_git_changes(d);
  CHECK(g.repo && g.branch == "main");
  CHECK(g.files.size() == 3);
  if (g.files.size() == 3) {
    CHECK(g.files[0].path == "a.txt" && g.files[0].added == 2 && g.files[0].removed == 1);
    CHECK(g.files[1].path == "gone.txt" && g.files[1].status == 'D' && g.files[1].removed == 1);
    CHECK(g.files[2].path == "new.txt" && g.files[2].status == '?' && g.files[2].added == 2);
    const FileDiff a = read_file_diff(d, g.files[0]);
    bool added_four = false;
    for (const DiffLine& l : a.lines) added_four = added_four || (l.kind == '+' && l.text == "four");
    CHECK(added_four);
    const FileDiff n = read_file_diff(d, g.files[2]);
    CHECK(n.lines.size() == 3 && n.lines[1].kind == '+' && n.lines[2].text == "world");
  }
  CHECK(g.added == 4 && g.removed == 2);

  // From a folder inside it, paths are still from the top.
  CHECK(std::system(("mkdir -p " + d + "/sub").c_str()) == 0);
  CHECK(read_git_changes(d + "/sub").files.size() == 3);
  std::system(("rm -rf " + d).c_str());
  CHECK(!read_git_changes("/").repo);
}

void loader() {
  std::atomic<int> ready{0};
  {
    Loader<int> l([&] { ++ready; });
    CHECK(!l.value());
    l.load([](const std::atomic<bool>&) { return 7; });
    for (int i = 0; i < 200 && l.busy(); ++i) usleep(5000);
    CHECK(l.value() && *l.value() == 7);
    l.load([](const std::atomic<bool>&) { return 8; });
    for (int i = 0; i < 200 && l.busy(); ++i) usleep(5000);
    CHECK(*l.value() == 8);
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
