#pragma once

#include "undo.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tools.hpp"
#include "util.hpp"

namespace ax {
namespace undo_detail {

namespace fs = std::filesystem;

constexpr int64_t kMaxFile = 50 << 20;
constexpr int64_t kMaxIgnoredFile = 5 << 20;
constexpr int64_t kMaxTotal = int64_t{2} << 30;
constexpr size_t kMaxFiles = 100000;
constexpr int kMaxDepth = 5;  // of repositories inside each other
constexpr long kGitMs = 120000;
constexpr int kLockMs = 300000;  // a clean-up that has to finish can take a while
constexpr long kCleanMs = 3600000;
constexpr int64_t kMinFree = int64_t{1} << 30;      // of the disk
constexpr int64_t kMaxLoose = 50 << 20;             // pack once there is more than this, or more
constexpr int64_t kMaxLooseFiles = 2000;            // files than this
constexpr int64_t kDay = 24 * 60 * 60;
constexpr size_t kKeep = 5;                         // turns, or saves outside them, that are never dropped
constexpr const char* kDeleting = ".deleting-";
constexpr const char* kRef = "refs/ax/timeline";
// Saved with the files: NUL-ended records of unusual permissions ("m<octal> <path>"), what was left
// out ("u<path>") and the project's refs ("r<id> <ref>").
constexpr const char* kMeta = ".ax-undo-meta";
constexpr const char* kNone = "0000000000000000000000000000000000000000";

// Text and names.

// Calls `use` for each NUL-ended part, however the text is split.
class Parts {
 public:
  explicit Parts(std::function<void(std::string)> use) : use_(std::move(use)) {}
  bool feed(std::string_view text) {
    while (!text.empty()) {
      const size_t nul = text.find('\0');
      part_ += text.substr(0, nul);
      if (nul == std::string_view::npos) break;
      use_(std::exchange(part_, {}));
      text.remove_prefix(nul + 1);
    }
    return true;
  }

 private:
  std::function<void(std::string)> use_;
  std::string part_;  // the start of a part whose end hasn't come
};

// The first line of `s`, without NULs and no longer than `max`.
inline std::string one_line(std::string s, size_t max) {
  if (const size_t end = s.find_first_of("\r\n"); end != std::string::npos) s.resize(end);
  std::erase(s, '\0');
  return clip_text(s, max);
}

inline std::string hex64(uint64_t value) {
  char buf[24];
  std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(value));
  return buf;
}

inline std::string hash_text(const std::string& s) {
  uint64_t hash = 1469598103934665603ull;  // FNV-1a. What uses this checks that two folders don't share one
  for (unsigned char c : s) {
    hash ^= c;
    hash *= 1099511628211ull;
  }
  return hex64(hash);
}

// The name of the folder with a project's saves.
inline std::string saves_name(const fs::path& root) {
  constexpr size_t kShown = 40;  // of the project's own name, so the folder can be recognized
  std::string name = root.filename().string().substr(0, kShown);
  std::replace_if(
      name.begin(), name.end(),
      [](unsigned char c) { return !std::isalnum(c) && c != '-' && c != '_'; }, '_');
  return name + "-" + hash_text(root.string());
}

inline std::string size_text(int64_t bytes) {
  const bool giga = bytes >= int64_t{1} << 30;
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.1f %s", static_cast<double>(bytes) / (giga ? 1 << 30 : 1 << 20), giga ? "GB" : "MB");
  return buf;
}

// Whether a save that left these out also left out `path`: it, or a folder it is in.
inline bool covers(const std::set<std::string>& left_out, const std::string& file) {
  std::string path = file;
  for (;;) {
    if (left_out.count(path)) return true;
    const size_t slash = path.rfind('/');
    if (slash == std::string::npos) return false;
    path.resize(slash);
  }
}

// Files and folders.

inline uint32_t default_perm(const std::string& mode) {
  if (mode == "100755") return 0755;
  return mode == "100644" ? 0644 : 0;
}

inline bool is_link(const std::string& mode) { return mode == "120000"; }

// The status of `path` itself, not of what it links to.
inline std::optional<struct stat> own_status(const std::string& path) {
  struct stat st {};
  if (lstat(path.c_str(), &st) != 0) return std::nullopt;
  return st;
}

inline int64_t ns(const struct stat& st, bool changed) {
#if defined(__APPLE__)
  const timespec& t = changed ? st.st_ctimespec : st.st_mtimespec;
#else
  const timespec& t = changed ? st.st_ctim : st.st_mtim;
#endif
  return static_cast<int64_t>(t.tv_sec) * 1000000000 + t.tv_nsec;
}

inline std::time_t modified(const std::string& path) {
  const auto st = own_status(path);
  return st ? st->st_mtime : 0;
}

// When a project's saves were last used.
inline std::time_t last_used(const std::string& dir) {
  std::time_t latest = 0;
  for (const char* file : {"/used", "/index", "/root"}) latest = std::max(latest, modified(dir + file));
  return latest;
}

inline int64_t disk_size(const std::string& dir) {
  int64_t size = 0;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
    if (const auto st = own_status(it->path().string())) size += static_cast<int64_t>(st->st_blocks) * 512;
  return size;
}

inline bool write_whole(int fd, std::string_view data) {
  while (!data.empty()) {
    const ssize_t n = write(fd, data.data(), data.size());
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    data.remove_prefix(static_cast<size_t>(n));
  }
  return true;
}

// A file with no name that holds `data`, for a child's input or errors. -1 if it can't be made.
inline int temp_fd(const std::string& dir, const std::string& data) {
  std::string name = dir + "/tmp.XXXXXX";
  const int fd = mkstemp(name.data());
  if (fd < 0) return -1;
  unlink(name.c_str());
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  if (!write_whole(fd, data)) {
    close(fd);
    return -1;
  }
  lseek(fd, 0, SEEK_SET);
  return fd;
}

inline bool private_dir(const std::string& dir, std::string& error) {
  mkdir(dir.c_str(), 0700);
  const auto st = own_status(dir);
  const bool ours = st && S_ISDIR(st->st_mode) && st->st_uid == geteuid();
  if (ours && ((st->st_mode & 077) == 0 || chmod(dir.c_str(), 0700) == 0)) return true;
  error = dir + " must be a folder that only you can use";
  return false;
}

// Git.

// Runs git without the variables that could make it use another repository, such as one for dotfiles. The
// project is always the one ax runs in. They have to be unset: to git, an empty GIT_WORK_TREE is still one.
inline std::vector<std::string> plain_git() {
  static constexpr const char* kRedirecting[] = {"GIT_DIR",        "GIT_WORK_TREE",  "GIT_IMPLICIT_WORK_TREE",
                                                 "GIT_INDEX_FILE", "GIT_COMMON_DIR", "GIT_OBJECT_DIRECTORY",
                                                 "GIT_NAMESPACE",  "GIT_PREFIX"};
  std::vector<std::string> unset;
  for (const char* name : kRedirecting)
    if (std::getenv(name)) unset.insert(unset.end(), {"-u", name});
  if (unset.empty()) return {"git"};
  unset.insert(unset.begin(), "env");
  unset.push_back("git");
  return unset;
}

}  // namespace undo_detail

// One ax at a time uses a project's saves. A clean-up stops when another ax wants them.
class Undo::Lock {
 public:
  // Without `wait`, gives up at once if they are in use.
  Lock(const std::string& dir, std::string& error, const std::atomic<bool>* cancel = nullptr, bool wait = true) {
    const std::string path = dir + "/lock", wanted = dir + "/wanted";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(undo_detail::kLockMs);
    const auto may_retry = [&](int why) {
      if (why != EWOULDBLOCK && why != EINTR) return false;
      return wait && std::chrono::steady_clock::now() <= deadline && !(cancel && cancel->load());
    };
    for (;;) {
      fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
      if (fd_ < 0) {
        error = "cannot lock " + dir + ": " + std::strerror(errno);
        return;
      }
      const int why = take(path);
      if (why == 0) break;
      close(std::exchange(fd_, -1));
      if (!may_retry(why)) {
        error = why == EWOULDBLOCK ? "another serane is using this project's saved files" : std::strerror(why);
        return;
      }
      ask_for_it(wanted);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    unlink(wanted.c_str());
    remove_git_leftovers(dir);
  }
  ~Lock() {
    if (fd_ >= 0) close(fd_);
  }
  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;
  explicit operator bool() const { return fd_ >= 0; }
  int fd() const { return fd_; }

 private:
  // Locks the open file. Returns 0, or why not as an errno.
  int take(const std::string& path) const {
    if (flock(fd_, LOCK_EX | LOCK_NB) != 0) return errno;
    // If the folder has been deleted since it was opened, this locks nothing.
    struct stat mine {}, now {};
    const bool same = fstat(fd_, &mine) == 0 && stat(path.c_str(), &now) == 0 && mine.st_ino == now.st_ino &&
                      mine.st_dev == now.st_dev;
    return same ? 0 : EWOULDBLOCK;
  }

  // Tells the holder, such as a clean-up, that someone is waiting.
  static void ask_for_it(const std::string& wanted) {
    if (const int fd = ::open(wanted.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600); fd >= 0) close(fd);
  }

  // Lock files left by a git that was killed.
  static void remove_git_leftovers(const std::string& dir) {
    for (const char* name : {"index.lock", "packed-refs.lock", "refs/ax/timeline.lock", "HEAD.lock", "shallow.lock",
                             "objects/maintenance.lock", "gc.pid", "gc.pid.lock", "packed-refs.new"})
      unlink((dir + "/" + name).c_str());
  }

  int fd_ = -1;
};

}  // namespace ax
