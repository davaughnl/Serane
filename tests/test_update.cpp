// Comparing versions, and working out how the running serane was installed.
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
  const std::pair<const char*, const char*> releases[] = {{"v0.2.4", "0.2.4"}, {"1.10", "1.10"}};
  for (const auto& [tag, version] : releases) CHECK(release_version(tag) == version);
  for (const char* bad : {"", "v", "latest", "1.", ".1", "1..2", "1.2-rc1", "1.2;ls", "-1.2", "99999999999.1"})
    CHECK(release_version(bad).empty());

  struct Order {
    const char *a, *b;
    bool first_is_newer;
  };
  const Order orders[] = {{"0.2.10", "0.2.9", true},  {"1.0", "0.9.9", true},    {"0.2.3.1", "0.2.3", true},
                          {"0.2.3", "0.2.3", false},  {"0.2", "0.2.0", false},   {"0.2.2", "0.2.3", false},
                          {"", "0.2.3", false}};
  for (const Order& o : orders) CHECK(newer(o.a, o.b) == o.first_is_newer);
}

void touch(const fs::path& p) {
  fs::create_directories(p.parent_path());
  std::ofstream(p) << "x";
}

void installations(const fs::path& root) {
  using Kind = Installation::Kind;
  const auto at = [&](const char* relative) { return (root / relative).string(); };
  const auto find = [&](const char* program, const std::string& path) { return find_installation(at(program), path); };
  for (const char* file : {"share/0.2.3/bin/serane", "copy/serane", "build/serane", "brew/Cellar/serane/0.2.3/bin/serane"})
    touch(root / file);

  // install.sh: a link on PATH to <home>/current/bin/serane.
  fs::create_symlink("0.2.3", root / "share/current");
  fs::create_directories(root / "bin");
  fs::create_symlink(root / "share/current/bin/serane", root / "bin/serane");
  Installation i = find("bin/serane", "/nowhere::" + at("bin"));
  CHECK(i.kind == Kind::Script && i.home == at("share") && i.command == at("bin/serane"));
  CHECK(find("bin/serane", "/nowhere").kind == Kind::Other);

  // A copy on PATH, as cmake --install makes.
  i = find("copy/serane", at("copy"));
  CHECK(i.kind == Kind::Script && i.home.empty() && i.command == at("copy/serane"));

  // A build folder, also when a folder on PATH links to it, or has another serane.
  fs::create_directories(root / "links");
  fs::create_symlink(root / "build/serane", root / "links/serane");
  CHECK(find("build/serane", at("links") + ":" + at("copy")).kind == Kind::Other);

  // Homebrew.
  i = find("brew/Cellar/serane/0.2.3/bin/serane", "");
  CHECK(i.kind == Kind::Homebrew && i.brew == at("brew/bin/brew") && i.command == at("brew/bin/serane"));

  CHECK(find_installation("", "/bin").kind == Kind::Other);
}
// Why a step failed is its last line, without the prefix install.sh gives its messages.
void step_errors() {
  const std::atomic<bool> cancel{false};
  const auto why = [&](const char* script) { return run_step({"/bin/sh", "-c", script}, {}, cancel, 10000); };
  CHECK(why("echo downloading; echo 'serane: no release for riscv64 yet' >&2; exit 1") == "no release for riscv64 yet");
  CHECK(why("echo 'curl: (6) could not resolve host' >&2; exit 6") == "curl: (6) could not resolve host");
  CHECK(why("exit 3") == "/bin/sh failed (exit status 3)");
  CHECK(why("exit 0").empty());
}

}  // namespace

int main() {
  char dir[] = "/tmp/serane-update-XXXXXX";
  if (!mkdtemp(dir)) return 1;
  const fs::path root = fs::canonical(dir);
  versions();
  installations(root);
  step_errors();
  fs::remove_all(root);
  if (failures) std::fprintf(stderr, "%d failed\n", failures);
  else std::puts("update: all passed");
  return failures ? 1 : 0;
}
