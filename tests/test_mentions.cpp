// @ mentions: which words name files, what goes to the model, and which paths are offered as one is typed.
#include "file_index.hpp"
#include "mentions.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

#include "expect.hpp"

using namespace ax;
using expect::has;
using expect::ok;
using expect::require;
namespace fs = std::filesystem;

namespace {

// The files every case looks at, made once and removed at exit.
const std::string& folder() {
  struct Folder {
    std::string dir;
    Folder() {
      char name[] = "/tmp/serane_mentions_XXXXXX";
      dir = fs::canonical(mkdtemp(name)).string();
      const std::pair<const char*, std::string> files[] = {{"src/main.cpp", "int main() {}\n"},
                                                           {"src/ui/view.cpp", "// view\n"},
                                                           {"README.md", "# hello\n"},
                                                           {"my notes.txt", "spaced\n"},
                                                           {"logo.png", std::string("\x89PNG\0\0data", 10)}};
      for (const auto& [rel, text] : files) {
        const fs::path path = fs::path(dir) / rel;
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
      }
    }
    ~Folder() {
      std::error_code ec;
      fs::remove_all(dir, ec);
    }
  };
  static const Folder made;
  return made.dir;
}

// The names a message mentions.
std::vector<std::string> named(const std::string& message) {
  std::vector<std::string> names;
  for (const auto& m : find_mentions(message, folder())) names.push_back(m.rel);
  return names;
}

void finds_mentions() {
  using Names = std::vector<std::string>;
  ok(named("look at @src/main.cpp, and @README.md.") == Names{"src/main.cpp", "README.md"}, "punctuation trimmed");
  const auto quoted = find_mentions("@src/ and @\"my notes.txt\" and @src/ again", folder());
  require(quoted.size() == 2, "folders, quoted paths, each once");
  ok(quoted[0].dir && quoted[1].rel == "my notes.txt", "a folder is marked, a quoted path read whole");
  ok(named("mail me@README.md or @missing.txt").empty(), "emails and missing files aren't mentions");
  ok(named("(@README.md)").size() == 1, "an @ after a bracket counts");
  const auto found = find_mentions("@src/main.cpp", folder());
  require(found.size() == 1, "one mention");
  ok(found[0].path == folder() + "/src/main.cpp" && !found[0].dir, "with its full path, as a file");
}

void describes_them() {
  const std::string text = describe_mentions(find_mentions("@src/main.cpp @src @logo.png", folder()));
  for (const char* part : {"--- src/main.cpp ---\nint main() {}\n--- end of src/main.cpp ---",
                           "--- folder src ---\nmain.cpp\nui/\n", "logo.png: not text"})
    ok(has(text, part), part);
  ok(describe_mentions({}).empty(), "nothing for no mentions");
}

void partial_words() {
  const auto at_end = partial_mention("see @src/ma", 11);
  ok(at_end.found() && at_end.at == 4 && at_end.query == "src/ma" && at_end.end == 11, "word at the cursor");
  const auto inside = partial_mention("see @src/ma rest", 8);
  ok(inside.found() && inside.query == "src" && inside.end == 11, "cursor inside the word");
  ok(!partial_mention("see me@x", 8).found(), "an @ inside a word");
  ok(!partial_mention("see @src ", 9).found(), "after the word");
  ok(mention_text("a b.txt") == "@\"a b.txt\"" && mention_text("a.txt") == "@a.txt", "quoting");
}

void ranks_paths() {
  const std::vector<std::string> files{"src/ui/view.cpp", "src/view_model.cpp", "docs/review.md", "src/main.cpp",
                                       "README.md"};
  // The query, how many to ask for, how many must come back, and what they must start with.
  struct Ranking {
    const char* query;
    size_t limit, count;
    std::vector<std::string> first;
  };
  const Ranking rankings[] = {
      {"view", 10, 3, {"src/ui/view.cpp", "src/view_model.cpp", "docs/review.md"}},  // name prefix, name, anywhere
      {"", 3, 3, {"src/", "docs/", "README.md"}},                 // top level first when nothing is typed
      {"smc", 10, 2, {"src/main.cpp", "src/view_model.cpp"}}};    // letters in order, shorter first
  for (const Ranking& want : rankings) {
    const auto got = rank_paths(files, want.query, want.limit);
    require(got.size() >= want.count && (std::string(want.query) == "view" || got.size() == want.count), want.query);
    ok(std::equal(want.first.begin(), want.first.end(), got.begin()), want.query);
  }
  const auto inside = rank_paths(files, "src/", 10);
  ok(std::find(inside.begin(), inside.end(), "src/") == inside.end() && inside.size() == 4,
     "a chosen folder offers what's in it");
}

void indexes_files() {
  FileIndex index(folder());
  std::atomic<bool> ready{false};
  ok(!index.files([&] { ready = true; }), "nothing until the first listing");
  for (int i = 0; i < 500 && !ready; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  const auto files = index.files(nullptr);
  ok(ready && files && files->size() == 5, "lists the folder's files");
}

}  // namespace

int main() {
  return expect::run("mention", {{"finds mentions", finds_mentions},
                                 {"describes them", describes_them},
                                 {"partial words", partial_words},
                                 {"ranks paths", ranks_paths},
                                 {"indexes files", indexes_files}});
}
