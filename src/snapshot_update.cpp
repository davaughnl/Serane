// Brings a snapshot up to date from the paths a watcher saw touched (SPEC.md, F2).
// The full listing (take_snapshot) stays the ground truth: anything this can't answer exactly
// returns ok = false, and the caller takes a full snapshot instead.
#include "workspace.hpp"
#include "tools.hpp"
#include "shell_policy.hpp"
#include "run_process.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <filesystem>

namespace fs = std::filesystem;
namespace ax {
namespace {
constexpr size_t kMaxTouched = 20000;  // stat this many at most; a full listing is about as cheap
constexpr size_t kMaxAsked = 2000;     // paths to ask git about
constexpr size_t kChunk = 500;         // pathspecs per git call
constexpr long kGitTimeoutMs = 5000;

std::string base_name(const std::string& path) {
  const size_t slash = path.rfind('/');
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

// The touched path changes which files git lists, or whether this is a repository at all.
bool changes_listing(const std::string& path) {
  return path == ".git" || path == ".git/index" || path == ".git/info" || path == ".git/info/exclude" ||
         base_name(path) == ".gitignore";
}

bool has_entries_under(const Snapshot& snap, const std::string& dir) {
  const std::string prefix = dir + "/";
  auto it = snap.files.lower_bound(prefix);
  return it != snap.files.end() && it->first.compare(0, prefix.size(), prefix) == 0;
}

// The path to ask git about for a path the base doesn't know: its outermost directory that holds nothing
// the base knows, so a burst of writes into an ignored folder (build/) is one question, not thousands.
std::string question_for(const Snapshot& base, const std::string& path) {
  for (size_t slash = path.find('/'); slash != std::string::npos; slash = path.find('/', slash + 1)) {
    const std::string dir = path.substr(0, slash);
    if (!has_entries_under(base, dir)) return dir;
  }
  return path;
}

void erase_under(Snapshot& snap, const std::string& dir, const std::set<std::string>* keep = nullptr) {
  const std::string prefix = dir + "/";
  for (auto it = snap.files.lower_bound(prefix); it != snap.files.end() && it->first.compare(0, prefix.size(), prefix) == 0;) {
    if (keep && keep->contains(it->first)) ++it;
    else it = snap.files.erase(it);
  }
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
    for (size_t i = start; i < std::min(paths.size(), start + kChunk); ++i) argv.push_back(paths[i]);
    std::string partial;
    ProcResult r = run_process(argv, cwd, kGitTimeoutMs, cancel, env, [&](std::string_view chunk) {
      for (;;) {
        const size_t end = chunk.find('\0');
        partial.append(chunk.substr(0, end));
        if (end == std::string_view::npos) return true;
        out.insert(std::move(partial));
        partial.clear();
        chunk.remove_prefix(end + 1);
      }
    }, false, -1, devnull);
    ok = r.spawn_error.empty() && r.code == 0 && !r.timed_out && !r.interrupted;
  }
  if (devnull >= 0) close(devnull);
  return ok;
}

}  // namespace

Snapshot update_snapshot(const Snapshot& base, const std::string& cwd, const WatchBatch& touched,
                         const std::atomic<bool>* cancel) {
  if (!touched.complete || !base.ok || !base.git || touched.paths.size() > kMaxTouched) return {};
  for (const std::string& path : touched.paths)
    if (changes_listing(path)) return {};

  Snapshot snap = base;
  std::set<std::string> asked, dirs;
  for (const std::string& path : touched.paths) {
    if (path.empty() || path.rfind(".git/", 0) == 0) continue;  // git's own files and pikachu's sync cookies
    if (cancel && cancel->load()) return {};
    struct stat st {};
    if (lstat((fs::path(cwd) / path).c_str(), &st) != 0) {
      snap.files.erase(path);
      erase_under(snap, path);  // a directory that was deleted or renamed away
      continue;
    }
    if (S_ISDIR(st.st_mode)) {
      // Created, renamed here, or its entries changed: ask git for all of it.
      snap.files.erase(path);  // it may have been a file before
      dirs.insert(path);
      asked.insert(question_for(base, path));
    } else if (base.files.contains(path)) {
      snap.files.erase(path);
      add_to_snapshot(snap, cwd, path);  // gone if it is no longer a file or symlink
    } else {
      asked.insert(question_for(base, path));
    }
  }
  if (asked.size() > kMaxAsked) return {};

  if (!asked.empty()) {
    // A directory asked about covers the paths under it.
    std::vector<std::string> questions;
    for (const std::string& path : asked) {
      bool covered = false;
      for (size_t slash = path.find('/'); !covered && slash != std::string::npos; slash = path.find('/', slash + 1))
        covered = asked.contains(path.substr(0, slash));
      if (!covered) questions.push_back(path);
    }
    std::set<std::string> listed;
    if (!list(cwd, questions, listed, cancel)) return {};
    for (const std::string& dir : dirs) erase_under(snap, dir, &listed);  // what git no longer lists there
    for (const std::string& path : listed) {
      snap.files.erase(path);  // gone again since git listed it: then it isn't there
      add_to_snapshot(snap, cwd, path);
    }
  }
  snap.ok = snap.git = true;
  return snap;
}

}  // namespace ax
