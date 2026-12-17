// The incremental snapshot must agree with a full one, and the watcher must report what changed.
#include "workspace.hpp"
#include "watcher.hpp"

#include <unistd.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace ax;
namespace fs = std::filesystem;

static void check(bool ok, const std::string& message) { if (!ok) throw std::runtime_error(message); }
static void put(const fs::path& path, const std::string& text) {
  fs::create_directories(path.parent_path());
  std::ofstream(path) << text;
}
static void sh(const std::string& dir, const std::string& command) {
  const std::string full = "cd '" + dir + "' && " + command + " >/dev/null 2>&1";
  check(std::system(full.c_str()) == 0, "command failed: " + command);
}

struct Repo {
  std::string dir;
  Repo() {
    char name[] = "/tmp/gx_watch_XXXXXX";
    dir = fs::canonical(mkdtemp(name)).string();
    sh(dir, "git init -q .");
    put(fs::path(dir) / ".gitignore", "build/\n*.log\n");
    put(fs::path(dir) / "a.txt", "a\n");
    put(fs::path(dir) / "src/main.c", "int main(void) { return 0; }\n");
    put(fs::path(dir) / "src/util/u.c", "int u;\n");
    sh(dir, "git add -A && git -c user.email=t@t -c user.name=t commit -qm init");
  }
  ~Repo() { fs::remove_all(dir); }
  fs::path operator/(const std::string& rel) const { return fs::path(dir) / rel; }
};

static std::string differences(const Snapshot& a, const Snapshot& b) {
  const ChangeSet cs = diff_snapshots(a, b);
  std::string out;
  for (const auto& p : cs.created) out += " +" + p;
  for (const auto& p : cs.modified) out += " ~" + p;
  for (const auto& p : cs.deleted) out += " -" + p;
  return out;
}

// Changes the repository, then brings the snapshot up to date from `touched` and compares it to a full one.
template <typename Change>
static void same_as_full(const char* what, Change change, std::set<std::string> touched) {
  Repo repo;
  const Snapshot base = take_snapshot(repo.dir);
  check(base.ok && base.git, std::string(what) + ": base snapshot");
  change(repo);
  const Snapshot updated = update_snapshot(base, repo.dir, WatchBatch{std::move(touched)});
  const Snapshot full = take_snapshot(repo.dir);
  check(updated.ok, std::string(what) + ": update should be possible");
  check(updated.files == full.files, std::string(what) + ": differs from a full snapshot:" + differences(full, updated));
}

template <typename Change>
static void needs_full(const char* what, Change change, std::set<std::string> touched, bool complete = true) {
  Repo repo;
  const Snapshot base = take_snapshot(repo.dir);
  change(repo);
  check(!update_snapshot(base, repo.dir, WatchBatch{std::move(touched), complete}).ok,
        std::string(what) + ": must fall back to a full snapshot");
}

static void incremental_snapshots() {
  same_as_full("modify", [](Repo& r) { put(r / "a.txt", "changed\n"); }, {"a.txt"});
  same_as_full("new file", [](Repo& r) { put(r / "b.txt", "b\n"); }, {"b.txt"});
  same_as_full("new file in a new folder", [](Repo& r) { put(r / "new/deep/x.c", "x\n"); }, {"new/deep/x.c"});
  same_as_full("new folder, only the folder reported", [](Repo& r) { put(r / "new/deep/x.c", "x\n"); }, {"new"});
  same_as_full("delete", [](Repo& r) { fs::remove(r / "a.txt"); }, {"a.txt"});
  same_as_full("delete a folder", [](Repo& r) { fs::remove_all(r / "src/util"); }, {"src/util"});
  same_as_full("rename a folder", [](Repo& r) { fs::rename(r / "src", r / "lib"); }, {"src", "lib"});
  same_as_full("ignored files", [](Repo& r) {
    for (int i = 0; i < 3000; ++i) put(r / ("build/obj/f" + std::to_string(i) + ".o"), "o");
    put(r / "run.log", "log");
  }, [] {
    std::set<std::string> paths = {"run.log", "build"};
    for (int i = 0; i < 3000; ++i) paths.insert("build/obj/f" + std::to_string(i) + ".o");
    return paths;
  }());
  same_as_full("symlink", [](Repo& r) { fs::create_symlink("src", r / "link"); }, {"link"});
  same_as_full("file becomes a folder", [](Repo& r) {
    fs::remove(r / "a.txt");
    put(r / "a.txt/inner.txt", "i\n");
  }, {"a.txt", "a.txt/inner.txt"});
  same_as_full("folder reported, file inside deleted", [](Repo& r) { fs::remove(r / "src/util/u.c"); }, {"src/util"});
  same_as_full("git internals and cookies are skipped", [](Repo& r) { put(r / ".git/pikachu-sync-1-1", ""); },
               {".git/pikachu-sync-1-1", ".git/objects/ab"});
  same_as_full("nothing touched", [](Repo&) {}, {});

  needs_full("a .gitignore changed", [](Repo& r) { put(r / ".gitignore", "build/\n"); }, {".gitignore"});
  needs_full("a nested .gitignore", [](Repo& r) { put(r / "src/.gitignore", "*.c\n"); }, {"src/.gitignore"});
  needs_full("the index changed", [](Repo& r) {
    put(r / "forced.log", "f");
    sh(r.dir, "git add -f forced.log");
  }, {".git/index", "forced.log"});
  needs_full("an incomplete batch", [](Repo& r) { put(r / "a.txt", "x"); }, {"a.txt"}, false);

  Snapshot outside;  // not a repository: the walk has rules of its own, so always a full snapshot
  outside.ok = true;
  check(!update_snapshot(outside, "/tmp", WatchBatch{{"x"}}).ok, "a non-git base must fall back");
}

// A real watcher: what it reports, fed to update_snapshot, must give what a full snapshot gives.
template <typename Change>
static void watched(const char* what, Change change, const std::set<std::string>& expect, bool full = false) {
  Repo repo;
  auto watcher = make_watcher(repo.dir);
  check(watcher != nullptr, std::string(what) + ": a git repository on a local volume gets a watcher");
  watcher->drain(true);  // nothing before this counts
  const Snapshot base = take_snapshot(repo.dir);
  change(repo);
  const WatchBatch batch = watcher->drain(true);
  check(batch.complete, std::string(what) + ": the barrier confirms delivery");
  for (const auto& path : expect) check(batch.paths.contains(path), std::string(what) + ": reports " + path);
  for (const auto& path : batch.paths) check(path.rfind(".git/pikachu-sync-", 0) != 0, std::string(what) + ": cookies are not reported");
  const Snapshot updated = update_snapshot(base, repo.dir, batch);
  if (full) {
    check(!updated.ok, std::string(what) + ": needs a full snapshot");
    return;
  }
  const Snapshot truth = take_snapshot(repo.dir);
  check(updated.ok && updated.files == truth.files, std::string(what) + ": differs from a full snapshot:" + differences(truth, updated));
  check(watcher->drain(true).paths.empty(), std::string(what) + ": a drain takes everything");
}

static void live_watcher() {
  watched("modify", [](Repo& r) { put(r / "a.txt", "changed\n"); }, {"a.txt"});
  watched("new file in a new folder", [](Repo& r) { put(r / "new/deep/x.c", "x\n"); }, {"new/deep/x.c"});
  watched("delete", [](Repo& r) { fs::remove(r / "src/main.c"); }, {"src/main.c"});
  watched("rename a folder", [](Repo& r) { fs::rename(r / "src", r / "lib"); }, {"src", "lib"});
  watched("symlink", [](Repo& r) { fs::create_symlink("a.txt", r / "link"); }, {"link"});
  watched("ignored build output", [](Repo& r) {
    for (int i = 0; i < 200; ++i) put(r / ("build/f" + std::to_string(i) + ".o"), "o");
  }, {"build/f0.o"});
  watched("a shell command", [](Repo& r) { sh(r.dir, "printf x > a.txt && mkdir -p gen && echo y > gen/y.txt && rm src/util/u.c"); },
          {"a.txt", "gen/y.txt", "src/util/u.c"});
  watched("git add -f", [](Repo& r) {
    put(r / "forced.log", "f");
    sh(r.dir, "git add -f forced.log");
  }, {".git/index"}, true);
  watched("a .gitignore edit", [](Repo& r) { put(r / ".gitignore", "build/\n"); }, {".gitignore"}, true);

  {  // the barrier can't be confirmed when its cookie can't be written: then the batch is incomplete
    Repo repo;
    auto watcher = make_watcher(repo.dir);
    check(watcher != nullptr, "watcher for the barrier test");
    fs::permissions(repo / ".git", fs::perms::owner_write, fs::perm_options::remove);
    const bool complete = watcher->drain(true).complete;
    fs::permissions(repo / ".git", fs::perms::owner_write, fs::perm_options::add);
    check(!complete, "an unconfirmed barrier marks the batch incomplete");
    check(watcher->drain(true).complete, "and the next one is complete again");
  }
  {  // no watcher where it can't vouch for the result
    char name[] = "/tmp/gx_watch_plain_XXXXXX";
    const std::string plain = fs::canonical(mkdtemp(name)).string();
    check(make_watcher(plain) == nullptr, "a folder that isn't a repository gets no watcher");
    put(fs::path(plain) / ".git", "gitdir: /elsewhere\n");
    check(make_watcher(plain) == nullptr, "a worktree (.git file) gets no watcher");
    fs::remove_all(plain);
  }
}

int main() {
  try {
    incremental_snapshots();
#ifdef __APPLE__
    live_watcher();
#endif
    std::cout << "all watch tests passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
  }
}
