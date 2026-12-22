// Comparing versions, and working out how the running pikachu was installed.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include "update.hpp"

using namespace ax;
namespace fs = std::filesystem;

namespace {
int failures = 0;
#define CHECK(c)                                                          \
  do {                                                                    \
    if (!(c)) {                                                           \
      std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); \
      ++failures;                                                         \
    }                                                                     \
  } while (0)

void versions() {
  CHECK(release_version("v0.2.4") == "0.2.4" && release_version("1.10") == "1.10");
  for (const char* bad : {"", "v", "latest", "1.", ".1", "1..2", "1.2-rc1", "1.2;ls", "-1.2", "99999999999.1"})
    CHECK(release_version(bad).empty());
  CHECK(newer("0.2.10", "0.2.9") && newer("1.0", "0.9.9") && newer("0.2.3.1", "0.2.3"));
  CHECK(!newer("0.2.3", "0.2.3") && !newer("0.2", "0.2.0") && !newer("0.2.2", "0.2.3") && !newer("", "0.2.3"));
}

void touch(const fs::path& p) {
  fs::create_directories(p.parent_path());
  std::ofstream(p) << "x";
}

void installations(const fs::path& root) {
  using Kind = Installation::Kind;
  // install.sh: a link on PATH to <home>/current/bin/pikachu.
  touch(root / "share/0.2.3/bin/pikachu");
  fs::create_symlink("0.2.3", root / "share/current");
  fs::create_directories(root / "bin");
  fs::create_symlink(root / "share/current/bin/pikachu", root / "bin/pikachu");
  Installation i = find_installation((root / "bin/pikachu").string(), "/nowhere::" + (root / "bin").string());
  CHECK(i.kind == Kind::Script && i.home == (root / "share").string() && i.command == (root / "bin/pikachu").string());
  CHECK(find_installation((root / "bin/pikachu").string(), "/nowhere").kind == Kind::Other);

  // A copy on PATH, as cmake --install makes.
  touch(root / "copy/pikachu");
  i = find_installation((root / "copy/pikachu").string(), (root / "copy").string());
  CHECK(i.kind == Kind::Script && i.home.empty() && i.command == (root / "copy/pikachu").string());

  // A build folder, also when a folder on PATH links to it, or has another pikachu.
  touch(root / "build/pikachu");
  fs::create_directories(root / "links");
  fs::create_symlink(root / "build/pikachu", root / "links/pikachu");
  CHECK(find_installation((root / "build/pikachu").string(), (root / "links").string() + ":" + (root / "copy").string()).kind == Kind::Other);

  // Homebrew.
  touch(root / "brew/Cellar/pikachu/0.2.3/bin/pikachu");
  i = find_installation((root / "brew/Cellar/pikachu/0.2.3/bin/pikachu").string(), "");
  CHECK(i.kind == Kind::Homebrew && i.brew == (root / "brew/bin/brew").string() && i.command == (root / "brew/bin/pikachu").string());

  CHECK(find_installation("", "/bin").kind == Kind::Other);
}
}  // namespace

int main() {
  char dir[] = "/tmp/pikachu-update-XXXXXX";
  if (!mkdtemp(dir)) return 1;
  const fs::path root = fs::canonical(dir);
  versions();
  installations(root);
  fs::remove_all(root);
  if (failures) std::fprintf(stderr, "%d failed\n", failures);
  else std::puts("update: all passed");
  return failures ? 1 : 0;
}
