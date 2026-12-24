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
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tools.hpp"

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

inline bool inside(const fs::path& p, const fs::path& dir) {
  return std::mismatch(dir.begin(), dir.end(), p.begin(), p.end()).first == dir.end();
}

// Calls `use` for each NUL-ended part, however the text is split.
class Parts {
 public:
  explicit Parts(std::function<void(std::string)> use) : use_(std::move(use)) {}
  bool feed(std::string_view s) {
    for (size_t end; (end = s.find('\0')) != std::string_view::npos; s.remove_prefix(end + 1)) {
      part_.append(s.substr(0, end));
      use_(std::move(part_));
      part_.clear();
    }
    part_.append(s);
    return true;
  }

 private:
  std::function<void(std::string)> use_;
  std::string part_;
};

inline std::string one_line(std::string s, size_t max) {
  s = s.substr(0, s.find_first_of("\r\n"));
  s.erase(std::remove(s.begin(), s.end(), '\0'), s.end());
  return clip_text(s, max);
}

inline int64_t ns(const struct stat& st, bool changed) {
#if defined(__APPLE__)
  const timespec& t = changed ? st.st_ctimespec : st.st_mtimespec;
#else
  const timespec& t = changed ? st.st_ctim : st.st_mtim;
#endif
  return static_cast<int64_t>(t.tv_sec) * 1000000000 + t.tv_nsec;
}

inline std::string hash_text(const std::string& s) {
  uint64_t hash = 1469598103934665603ull;  // FNV-1a. What uses this checks that two folders don't share one
  for (unsigned char c : s) hash = (hash ^ c) * 1099511628211ull;
  char buf[24];
  std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(hash));
  return buf;
}

// The name of the folder with a project's saves.
inline std::string saves_name(const fs::path& root) {
  std::string name;
  for (char c : root.filename().string())
    if (name.size() < 40) name.push_back(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' ? c : '_');
  return name + "-" + hash_text(root.string());
}

inline uint32_t default_perm(const std::string& mode) { return mode == "100755" ? 0755 : mode == "100644" ? 0644 : 0; }

inline bool is_link(const std::string& mode) { return mode == "120000"; }

// A file with no name that holds `data`, for a child's input or errors. -1 if it can't be made.
inline int temp_fd(const std::string& dir, const std::string& data) {
  std::string name = dir + "/tmp.XXXXXX";
  const int fd = mkstemp(name.data());
  if (fd < 0) return -1;
  unlink(name.c_str());
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  for (size_t done = 0; done < data.size();) {
    const ssize_t n = write(fd, data.data() + done, data.size() - done);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      close(fd);
      return -1;
    }
    done += static_cast<size_t>(n);
  }
  lseek(fd, 0, SEEK_SET);
  return fd;
}

inline bool private_dir(const std::string& dir, std::string& error) {
  mkdir(dir.c_str(), 0700);
  struct stat st {};
  if (lstat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() &&
      ((st.st_mode & 077) == 0 || chmod(dir.c_str(), 0700) == 0))
    return true;
  error = dir + " must be a folder that only you can use";
  return false;
}

// Whether a save that left these out also left out `path`.
inline bool covers(const std::set<std::string>& left_out, const std::string& path) {
  for (size_t end = path.size(); end != std::string::npos; end = end ? path.rfind('/', end - 1) : std::string::npos)
    if (left_out.count(path.substr(0, end))) return true;
  return false;
}

// Runs git without the variables that could make it use another repository, such as one for dotfiles. The
// project is always the one ax runs in. They have to be unset: to git, an empty GIT_WORK_TREE is still one.
inline std::vector<std::string> plain_git() {
  std::vector<std::string> out;
  for (const char* name : {"GIT_DIR", "GIT_WORK_TREE", "GIT_IMPLICIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_COMMON_DIR",
                           "GIT_OBJECT_DIRECTORY", "GIT_NAMESPACE", "GIT_PREFIX"})
    if (std::getenv(name)) out.insert(out.end(), {"-u", name});
  if (!out.empty()) out.insert(out.begin(), "env");
  out.push_back("git");
  return out;
}

inline int64_t disk_size(const std::string& dir) {
  int64_t size = 0;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    struct stat st {};
    if (lstat(it->path().c_str(), &st) == 0) size += static_cast<int64_t>(st.st_blocks) * 512;
  }
  return size;
}

inline std::time_t modified(const std::string& path) {
  struct stat st {};
  return lstat(path.c_str(), &st) == 0 ? st.st_mtime : 0;
}

// When a project's saves were last used.
inline std::time_t last_used(const std::string& dir) {
  return std::max({modified(dir + "/used"), modified(dir + "/index"), modified(dir + "/root")});
}

inline std::string size_text(int64_t bytes) {
  char buf[32];
  if (bytes >= int64_t{1} << 30) std::snprintf(buf, sizeof buf, "%.1f GB", static_cast<double>(bytes) / (1 << 30));
  else std::snprintf(buf, sizeof buf, "%.1f MB", static_cast<double>(bytes) / (1 << 20));
  return buf;
}

}  // namespace undo_detail

// One ax at a time uses a project's saves. A clean-up stops when another ax wants them.
class Undo::Lock {
 public:
  // Without `wait`, gives up at once if they are in use.
  Lock(const std::string& dir, std::string& error, const std::atomic<bool>* cancel = nullptr, bool wait = true) {
    const std::string path = dir + "/lock", wanted = dir + "/wanted";
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(undo_detail::kLockMs);
    for (;;) {
      fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
      if (fd_ < 0) {
        error = "cannot lock " + dir + ": " + std::strerror(errno);
        return;
      }
      if (flock(fd_, LOCK_EX | LOCK_NB) == 0) {
        // If the folder has been deleted since it was opened, this locks nothing.
        struct stat mine {}, now {};
        if (fstat(fd_, &mine) == 0 && stat(path.c_str(), &now) == 0 && mine.st_ino == now.st_ino && mine.st_dev == now.st_dev) {
          unlink(wanted.c_str());
          // Left by a git that was killed.
          for (const char* name : {"index.lock", "packed-refs.lock", "refs/ax/timeline.lock", "HEAD.lock", "shallow.lock",
                                   "objects/maintenance.lock", "gc.pid", "gc.pid.lock", "packed-refs.new"})
            unlink((dir + "/" + name).c_str());
          return;
        }
        errno = EWOULDBLOCK;
      }
      const int why = errno;
      close(fd_);
      fd_ = -1;
      if ((why != EWOULDBLOCK && why != EINTR) || !wait || std::chrono::steady_clock::now() > end || (cancel && cancel->load())) {
        error = why == EWOULDBLOCK ? "another pikachu is using this project's saved files" : std::strerror(why);
        return;
      }
      if (const int fd = ::open(wanted.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600); fd >= 0) close(fd);
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }
  ~Lock() {
    if (fd_ >= 0) close(fd_);
  }
  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;
  explicit operator bool() const { return fd_ >= 0; }
  int fd() const { return fd_; }

 private:
  int fd_ = -1;
};


}  // namespace ax
