// Brings a snapshot up to date from the paths a watcher saw touched (SPEC.md, F2). The full listing stays the
// ground truth: whatever this can't answer exactly is not ok, and the caller takes a full snapshot instead.
#include "run_process.hpp"
#include "shell_policy.hpp"
#include "tools.hpp"
#include "workspace.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>

namespace fs = std::filesystem;

namespace ax {
namespace {

constexpr size_t kMaxTouched = 20000;  // stat at most this many; beyond it a full listing is about as cheap
constexpr size_t kMaxAsked = 2000;     // paths to ask git about
constexpr size_t kChunk = 500;         // pathspecs per git call
constexpr long kGitTimeoutMs = 5000;

// The touched path changes which files git lists, or whether this is a repository at all.
bool changes_listing(const std::string& path) {
  return path == ".git" || path == ".git/index" || path == ".git/info" || path == ".git/info/exclude" ||
         fs::path(path).filename() == ".gitignore";
}

// Calls fn on each ancestor directory of `path`, outermost first, until one returns true.
template <class Fn>
bool any_ancestor(const std::string& path, Fn fn) {
  for (size_t slash = path.find('/'); slash != path.npos; slash = path.find('/', slash + 1))
    if (fn(path.substr(0, slash))) return true;
  return false;
}

// The path to ask git about for one the base doesn't know: its outermost directory holding nothing the base knows,
// so a burst of writes into an ignored folder (build/) is one question, not thousands.
std::string question_for(const Snapshot& base, const std::string& path) {
  std::string question = path;
  any_ancestor(path, [&](const std::string& dir) {
    const std::string prefix = dir + "/";
    const auto known = base.files.lower_bound(prefix);
    if (known != base.files.end() && known->first.starts_with(prefix)) return false;
    question = dir;
    return true;
  });
  return question;
}

void erase_under(Snapshot& snap, const std::string& dir, const std::set<std::string>& keep = {}) {
  const std::string prefix = dir + "/";
  for (auto it = snap.files.lower_bound(prefix); it != snap.files.end() && it->first.starts_with(prefix);)
    it = keep.contains(it->first) ? std::next(it) : snap.files.erase(it);
}

// What git lists for these paths, as the full listing would. False if git couldn't answer.
bool list(const std::string& cwd, const std::vector<std::string>& paths, std::set<std::string>& out,
          const std::atomic<bool>* cancel) {
  EnvList env = git_safe_env();
  env.push_back({"GIT_LITERAL_PATHSPECS", "1"});
  const int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);  // warnings must not mix with the list
  bool ok = true;
  for (size_t start = 0; ok && start < paths.size(); start += kChunk) {
    std::vector<std::string> argv = {"git", "-C", cwd, "ls-files", "-z", "-co", "--exclude-standard", "--"};
    argv.insert(argv.end(), paths.begin() + start, paths.begin() + std::min(paths.size(), start + kChunk));
    std::string partial;  // a path split between two chunks
    auto collect = [&](std::string_view chunk) {
      for (size_t end; (end = chunk.find('\0')) != chunk.npos; chunk.remove_prefix(end + 1)) {
        partial += chunk.substr(0, end);
        out.insert(std::move(partial));
        partial.clear();
      }
      partial += chunk;
      return true;
    };
    const auto r = run_process(argv, cwd, kGitTimeoutMs, cancel, env, collect, false, -1, devnull);
    ok = r.spawn_error.empty() && r.code == 0 && !r.timed_out && !r.interrupted;
  }
  if (devnull >= 0) close(devnull);
  return ok;
}

}  // namespace

Snapshot update_snapshot(const Snapshot& base, const std::string& cwd, const WatchBatch& touched,
                         const std::atomic<bool>* cancel) {
  if (!touched.complete || !base.ok || !base.git || touched.paths.size() > kMaxTouched ||
      std::any_of(touched.paths.begin(), touched.paths.end(), changes_listing))
    return {};

  Snapshot snap = base;
  std::set<std::string> asked, dirs;
  for (const std::string& path : touched.paths) {
    if (path.empty() || path.starts_with(".git/")) continue;  // git's own files and serane's sync cookies
    if (cancel && cancel->load()) return {};
    struct stat st {};
    if (lstat((fs::path(cwd) / path).c_str(), &st) != 0) {
      snap.files.erase(path);
      erase_under(snap, path);  // a directory that was deleted or renamed away
    } else if (S_ISDIR(st.st_mode)) {
      // Created, renamed here, or its entries changed: ask git for all of it.
      snap.files.erase(path);  // it may have been a file before
      dirs.insert(path);
      asked.insert(question_for(base, path));
    } else if (base.files.contains(path)) {
      snap.files.erase(path);
      add_to_snapshot(snap, cwd, path);  // stays gone if it is no longer a file or symlink
    } else {
      asked.insert(question_for(base, path));
    }
  }
  if (asked.size() > kMaxAsked) return {};

  if (!asked.empty()) {
    std::vector<std::string> questions;  // a directory asked about covers the paths under it
    for (const std::string& path : asked)
      if (!any_ancestor(path, [&](const std::string& dir) { return asked.contains(dir); })) questions.push_back(path);
    std::set<std::string> listed;
    if (!list(cwd, questions, listed, cancel)) return {};
    for (const std::string& dir : dirs) erase_under(snap, dir, listed);  // what git no longer lists there
    for (const std::string& path : listed) {
      snap.files.erase(path);  // if it went away since git listed it, it isn't there
      add_to_snapshot(snap, cwd, path);
    }
  }
  snap.ok = snap.git = true;
  return snap;
}

}  // namespace ax
