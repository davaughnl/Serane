// @ mentions: which words name files, what goes to the model, and which paths are offered as one is typed.
#include "file_index.hpp"
#include "mentions.hpp"

#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace ax;
namespace fs = std::filesystem;

static void check(bool ok, const std::string& message) {
  if (!ok) throw std::runtime_error(message);
}
static void put(const fs::path& path, const std::string& text) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << text;
}

struct Folder {
  std::string dir;
  Folder() {
    char name[] = "/tmp/pikachu_mentions_XXXXXX";
    dir = fs::canonical(mkdtemp(name)).string();
    put(fs::path(dir) / "src/main.cpp", "int main() {}\n");
    put(fs::path(dir) / "src/ui/view.cpp", "// view\n");
    put(fs::path(dir) / "README.md", "# hello\n");
    put(fs::path(dir) / "my notes.txt", "spaced\n");
    put(fs::path(dir) / "logo.png", std::string("\x89PNG\0\0data", 10));
  }
  ~Folder() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

static void finds_mentions(const Folder& f) {
  auto m = find_mentions("look at @src/main.cpp, and @README.md.", f.dir);
  check(m.size() == 2, "two mentions, punctuation trimmed");
  check(m[0].rel == "src/main.cpp" && m[0].path == f.dir + "/src/main.cpp" && !m[0].dir, "first mention");
  check(m[1].rel == "README.md", "trailing full stop trimmed");

  m = find_mentions("@src/ and @\"my notes.txt\" and @src/ again", f.dir);
  check(m.size() == 2 && m[0].dir && m[1].rel == "my notes.txt", "folders, quoted paths, each once");

  check(find_mentions("mail me@README.md or @missing.txt", f.dir).empty(), "emails and missing files aren't mentions");
  check(find_mentions("(@README.md)", f.dir).size() == 1, "an @ after a bracket counts");
}

static void describes_them(const Folder& f) {
  const std::string d = describe_mentions(find_mentions("@src/main.cpp @src @logo.png", f.dir));
  check(d.find("--- src/main.cpp ---\nint main() {}\n--- end of src/main.cpp ---") != std::string::npos, "file text");
  check(d.find("--- folder src ---\nmain.cpp\nui/\n") != std::string::npos, "folder listing");
  check(d.find("logo.png: not text") != std::string::npos, "binary files left out");
  check(describe_mentions({}).empty(), "nothing for no mentions");
}

static void partial_words() {
  auto p = partial_mention("see @src/ma", 11);
  check(p.found() && p.at == 4 && p.query == "src/ma" && p.end == 11, "word at the cursor");
  p = partial_mention("see @src/ma rest", 8);
  check(p.found() && p.query == "src" && p.end == 11, "cursor inside the word");
  check(!partial_mention("see me@x", 8).found(), "an @ inside a word");
  check(!partial_mention("see @src ", 9).found(), "after the word");
  check(mention_text("a b.txt") == "@\"a b.txt\"" && mention_text("a.txt") == "@a.txt", "quoting");
}

static void ranks_paths() {
  const std::vector<std::string> files{"src/ui/view.cpp", "src/view_model.cpp", "docs/review.md", "src/main.cpp", "README.md"};
  auto r = rank_paths(files, "view", 10);
  check(r.size() >= 3 && r[0] == "src/ui/view.cpp" && r[1] == "src/view_model.cpp" && r[2] == "docs/review.md",
        "name prefix, then name, then anywhere");
  r = rank_paths(files, "", 3);
  check(r.size() == 3 && r[0] == "src/" && r[1] == "docs/" && r[2] == "README.md", "top level first when nothing is typed");
  r = rank_paths(files, "src/", 10);
  check(std::find(r.begin(), r.end(), "src/") == r.end() && r.size() == 4, "a chosen folder offers what's in it");
  r = rank_paths(files, "smc", 10);
  check(r.size() == 2 && r[0] == "src/main.cpp" && r[1] == "src/view_model.cpp", "letters in order, shorter first");
}

static void indexes_files(const Folder& f) {
  FileIndex index(f.dir);
  std::atomic<bool> ready{false};
  check(!index.files([&] { ready = true; }), "nothing until the first listing");
  for (int i = 0; i < 500 && !ready; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  const auto files = index.files(nullptr);
  check(ready && files && files->size() == 5, "lists the folder's files");
}

int main() {
  try {
    Folder f;
    finds_mentions(f);
    describes_them(f);
    partial_words();
    ranks_paths();
    indexes_files(f);
    std::cout << "all mention tests passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
  }
}
