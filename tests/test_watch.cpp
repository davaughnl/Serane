// The incremental snapshot must agree with a full one, and the watcher must report what changed.
#include "workspace.hpp"
#include "watcher.hpp"

#include <unistd.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <stdexcept>
#include <utility>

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

static std::string temp_dir(std::string pattern) { return fs::canonical(mkdtemp(pattern.data())).string(); }

// A repository with one commit, removed afterwards.
struct Repo {
  std::string dir = temp_dir("/tmp/gx_watch_XXXXXX");
  Repo() {
    sh(dir, "git init -q .");
    write(".gitignore", "build/\n*.log\n");
    write("a.txt", "a\n");
    write("src/main.c", "int main(void) { return 0; }\n");
    write("src/util/u.c", "int u;\n");
    sh(dir, "git add -A && git -c user.email=t@t -c user.name=t commit -qm init");
  }
  ~Repo() { fs::remove_all(dir); }
  fs::path operator/(const std::string& rel) const { return fs::path(dir) / rel; }
  void write(const std::string& rel, const std::string& text) const { put(*this / rel, text); }
};

using Paths = std::set<std::string>;
using Change = void (*)(Repo&);

static void modify(Repo& r) { r.write("a.txt", "changed\n"); }
static void add_deep(Repo& r) { r.write("new/deep/x.c", "x\n"); }
static void rename_src(Repo& r) { fs::rename(r / "src", r / "lib"); }
static void force_add_ignored(Repo& r) {
  r.write("forced.log", "f");
  sh(r.dir, "git add -f forced.log");
}
static void drop_log_ignore(Repo& r) { r.write(".gitignore", "build/\n"); }

static std::string object_file(const std::string& folder, int i) { return folder + std::to_string(i) + ".o"; }

static std::string differences(const Snapshot& a, const Snapshot& b) {
  const ChangeSet changes = diff_snapshots(a, b);
  std::string out;
  for (const auto& [mark, paths] : {std::pair{" +", &changes.created}, std::pair{" ~", &changes.modified}, std::pair{" -", &changes.deleted}})
    for (const auto& path : *paths) out += mark + path;
  return out;
}

// Changes the repository, then brings the snapshot up to date from `touched` and compares it to a full one.
struct Incremental {
  const char* what;
  Change change;
  Paths touched;
};

static void same_as_full(const Incremental& c) {
  Repo repo;
  const std::string what = c.what;
  const Snapshot base = take_snapshot(repo.dir);
  check(base.ok && base.git, what + ": base snapshot");
  c.change(repo);
  const Snapshot updated = update_snapshot(base, repo.dir, WatchBatch{c.touched});
  const Snapshot full = take_snapshot(repo.dir);
  check(updated.ok, what + ": update should be possible");
  check(updated.files == full.files, what + ": differs from a full snapshot:" + differences(full, updated));
}

static void needs_full(const Incremental& c, bool complete = true) {
  Repo repo;
  const Snapshot base = take_snapshot(repo.dir);
  c.change(repo);
  check(!update_snapshot(base, repo.dir, WatchBatch{c.touched, complete}).ok,
        std::string(c.what) + ": must fall back to a full snapshot");
}

static Paths ignored_output() {
  Paths paths = {"run.log", "build"};
  for (int i = 0; i < 3000; ++i) paths.insert(object_file("build/obj/f", i));
  return paths;
}

static void updates_match_full_snapshots() {
  const Incremental cases[] = {
      {"modify", modify, {"a.txt"}},
      {"new file", [](Repo& r) { r.write("b.txt", "b\n"); }, {"b.txt"}},
      {"new file in a new folder", add_deep, {"new/deep/x.c"}},
      {"new folder, only the folder reported", add_deep, {"new"}},
      {"delete", [](Repo& r) { fs::remove(r / "a.txt"); }, {"a.txt"}},
      {"delete a folder", [](Repo& r) { fs::remove_all(r / "src/util"); }, {"src/util"}},
      {"rename a folder", rename_src, {"src", "lib"}},
      {"ignored files",
       [](Repo& r) {
         for (int i = 0; i < 3000; ++i) r.write(object_file("build/obj/f", i), "o");
         r.write("run.log", "log");
       },
       ignored_output()},
      {"symlink", [](Repo& r) { fs::create_symlink("src", r / "link"); }, {"link"}},
      {"file becomes a folder",
       [](Repo& r) {
         fs::remove(r / "a.txt");
         r.write("a.txt/inner.txt", "i\n");
       },
       {"a.txt", "a.txt/inner.txt"}},
      {"folder reported, file inside deleted", [](Repo& r) { fs::remove(r / "src/util/u.c"); }, {"src/util"}},
      {"git internals and cookies are skipped", [](Repo& r) { r.write(".git/serane-sync-1-1", ""); },
       {".git/serane-sync-1-1", ".git/objects/ab"}},
      {"nothing touched", [](Repo&) {}, {}},
  };
  for (const Incremental& c : cases) same_as_full(c);
}

static void updates_that_cannot_be_trusted() {
  needs_full({"a .gitignore changed", drop_log_ignore, {".gitignore"}});
  needs_full({"a nested .gitignore", [](Repo& r) { r.write("src/.gitignore", "*.c\n"); }, {"src/.gitignore"}});
  needs_full({"the index changed", force_add_ignored, {".git/index", "forced.log"}});
  needs_full({"an incomplete batch", [](Repo& r) { r.write("a.txt", "x"); }, {"a.txt"}}, false);

  Snapshot outside;  // not a repository: the walk has rules of its own, so always a full snapshot
  outside.ok = true;
  check(!update_snapshot(outside, "/tmp", WatchBatch{{"x"}}).ok, "a non-git base must fall back");
}

// A real watcher: what it reports, fed to update_snapshot, must give what a full snapshot gives.
struct Watched {
  const char* what;
  Change change;
  Paths reports;
  bool full = false;  // too much changed for an update
};

static void watched(const Watched& c) {
  Repo repo;
  const std::string what = c.what;
  auto watcher = make_watcher(repo.dir);
  check(watcher != nullptr, what + ": a git repository on a local volume gets a watcher");
  watcher->drain(true);  // nothing before this counts
  const Snapshot base = take_snapshot(repo.dir);
  c.change(repo);
  const WatchBatch batch = watcher->drain(true);
  check(batch.complete, what + ": the barrier confirms delivery");
  for (const auto& path : c.reports) check(batch.paths.contains(path), what + ": reports " + path);
  for (const auto& path : batch.paths) check(!path.starts_with(".git/serane-sync-"), what + ": cookies are not reported");

  const Snapshot updated = update_snapshot(base, repo.dir, batch);
  if (c.full) {
    check(!updated.ok, what + ": needs a full snapshot");
    return;
  }
  const Snapshot truth = take_snapshot(repo.dir);
  check(updated.ok && updated.files == truth.files, what + ": differs from a full snapshot:" + differences(truth, updated));
  check(watcher->drain(true).paths.empty(), what + ": a drain takes everything");
}

static void watcher_reports() {
  const Watched cases[] = {
      {"modify", modify, {"a.txt"}},
      {"new file in a new folder", add_deep, {"new/deep/x.c"}},
      {"delete", [](Repo& r) { fs::remove(r / "src/main.c"); }, {"src/main.c"}},
      {"rename a folder", rename_src, {"src", "lib"}},
      {"symlink", [](Repo& r) { fs::create_symlink("a.txt", r / "link"); }, {"link"}},
      {"ignored build output",
       [](Repo& r) {
         for (int i = 0; i < 200; ++i) r.write(object_file("build/f", i), "o");
       },
       {"build/f0.o"}},
      {"a shell command", [](Repo& r) { sh(r.dir, "printf x > a.txt && mkdir -p gen && echo y > gen/y.txt && rm src/util/u.c"); },
       {"a.txt", "gen/y.txt", "src/util/u.c"}},
      {"git add -f", force_add_ignored, {".git/index"}, true},
      {"a .gitignore edit", drop_log_ignore, {".gitignore"}, true},
  };
  for (const Watched& c : cases) watched(c);
}

// The barrier can't be confirmed when its cookie can't be written: then the batch is incomplete.
static void unconfirmed_barrier() {
  Repo repo;
  auto watcher = make_watcher(repo.dir);
  check(watcher != nullptr, "watcher for the barrier test");
  fs::permissions(repo / ".git", fs::perms::owner_write, fs::perm_options::remove);
  const bool complete = watcher->drain(true).complete;
  fs::permissions(repo / ".git", fs::perms::owner_write, fs::perm_options::add);
  check(!complete, "an unconfirmed barrier marks the batch incomplete");
  check(watcher->drain(true).complete, "and the next one is complete again");
}

// No watcher where it can't vouch for the result.
static void no_watcher() {
  const std::string plain = temp_dir("/tmp/gx_watch_plain_XXXXXX");
  check(make_watcher(plain) == nullptr, "a folder that isn't a repository gets no watcher");
  put(fs::path(plain) / ".git", "gitdir: /elsewhere\n");
  check(make_watcher(plain) == nullptr, "a worktree (.git file) gets no watcher");
  fs::remove_all(plain);
}

int main() {
  try {
    updates_match_full_snapshots();
    updates_that_cannot_be_trusted();
#ifdef __APPLE__
    watcher_reports();
    unconfirmed_barrier();
    no_watcher();
#endif
    std::cout << "all watch tests passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
  }
}
