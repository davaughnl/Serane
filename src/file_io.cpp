// Reading files, and replacing them without losing data.
#include "file_io.hpp"

#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <copyfile.h>
#else
#include <sys/xattr.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <vector>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace ax {

namespace {

constexpr size_t kMaxReadBytes = 16 << 20;  // largest file read_all will load

}  // namespace

std::string read_text_or_empty(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  if (!f) return "";
  std::ostringstream ss;
  ss << f.rdbuf();
  return std::move(ss).str();
}

bool try_read_text(const fs::path& p, std::string& out) {
  std::ifstream f(p, std::ios::binary);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  out = ss.str();
  return true;
}

bool read_all(const fs::path& p, std::string& out, std::string& error) {
  std::error_code ec;
  if (!fs::exists(p, ec)) { error = "file not found: " + p.string(); return false; }
  if (fs::is_directory(p, ec)) { error = p.string() + " is a directory (use bash ls)"; return false; }
  auto size = fs::file_size(p, ec);
  if (!ec && size > kMaxReadBytes) { error = "file too large (" + std::to_string(size) + " bytes)"; return false; }
  std::ifstream f(p, std::ios::binary);
  if (!f) { error = "cannot open " + p.string(); return false; }
  std::ostringstream ss;
  ss << f.rdbuf();
  out = std::move(ss).str();
  return true;
}

namespace {

bool write_fd_all(int fd, const std::string& data) {
  for (size_t done = 0; done < data.size();) {
    const ssize_t n = write(fd, data.data() + done, data.size() - done);
    if (n > 0) done += static_cast<size_t>(n);
    else if (n == 0) { errno = EIO; return false; }
    else if (errno != EINTR) return false;
  }
  return true;
}

// Some network filesystems can't sync; that isn't a failed write.
bool sync_fd(int fd) { return fsync(fd) == 0 || errno == EINVAL || errno == ENOTSUP; }

// Gives `to` the owner, permissions, ACL and extended attributes of `from`.
bool copy_metadata(int from, int to, const struct stat& st) {
  struct stat now {};
  if (fstat(to, &now) != 0) return false;
  if ((now.st_uid != st.st_uid || now.st_gid != st.st_gid) && fchown(to, st.st_uid, st.st_gid) != 0) return false;
#ifdef __APPLE__
  if (fcopyfile(from, to, nullptr, COPYFILE_ACL | COPYFILE_XATTR) != 0) return false;
#else
  const ssize_t size = flistxattr(from, nullptr, 0);
  if (size < 0 && errno != ENOTSUP) return false;
  if (size > 0) {
    std::string names(static_cast<size_t>(size), '\0');
    const ssize_t got = flistxattr(from, names.data(), names.size());
    if (got < 0) return false;
    names.resize(static_cast<size_t>(got));
    for (size_t pos = 0; pos < names.size(); pos += std::strlen(names.c_str() + pos) + 1) {
      const char* name = names.c_str() + pos;
      const ssize_t len = fgetxattr(from, name, nullptr, 0);
      if (len < 0) return false;
      std::string value(static_cast<size_t>(len), '\0');
      if (fgetxattr(from, name, value.data(), value.size()) != len) return false;
      // New files usually get the right SELinux label by themselves.
      if (fsetxattr(to, name, value.data(), value.size(), 0) != 0 && std::strcmp(name, "security.selinux") != 0)
        return false;
    }
  }
#endif
  return fchmod(to, st.st_mode & 07777) == 0;  // last: changing the owner can clear bits
}

// For files that can't be replaced by a rename. Nothing is cut off until all of
// the new content is written, and the old content is put back if that fails.
bool write_in_place(const fs::path& p, const std::string& data, bool regular, std::string& error,
                    const std::function<std::string()>& before_replace) {
  std::string old;
  if (regular && !read_all(p, old, error)) return false;  // couldn't be put back
  if (before_replace && !(error = before_replace()).empty()) return false;
  const int fd = open(p.c_str(), O_WRONLY | O_CLOEXEC);
  if (fd < 0) { error = "cannot write " + p.string() + ": " + std::strerror(errno); return false; }
  bool ok = write_fd_all(fd, data) && (!regular || (ftruncate(fd, static_cast<off_t>(data.size())) == 0 && sync_fd(fd)));
  int why = errno;
  if (!ok) {
    error = "write failed for " + p.string() + ": " + std::strerror(why);
    if (regular) {
      const bool restored = lseek(fd, 0, SEEK_SET) == 0 && write_fd_all(fd, old) &&
                            ftruncate(fd, static_cast<off_t>(old.size())) == 0 && sync_fd(fd);
      error += restored ? " (its old content was kept)" : " (THE FILE MAY BE DAMAGED: its old content couldn't be put back)";
    }
  }
  if (close(fd) != 0 && ok) {
    error = "write failed for " + p.string() + ": " + std::strerror(errno);
    ok = false;
  }
  return ok;
}

}  // namespace

// Follows symlinks at the end of `p`, even to a file that doesn't exist yet. Approvals use this too,
// so they check the file that would be written.
bool follow_links(fs::path& p) {
  std::error_code ec;
  for (int hops = 0; fs::is_symlink(fs::symlink_status(p, ec)); ++hops) {
    const fs::path to = fs::read_symlink(p, ec);
    if (ec || hops >= 40) return false;
    // Not lexically_normal(): in link/.., the link has to be followed first.
    p = to.is_absolute() ? to : p.parent_path() / to;
  }
  return true;
}

bool write_all(const std::string& path, const std::string& data, std::string& error,
               const std::function<std::string()>& before_replace) {
  // Write to the file a symlink leads to, and keep the link.
  fs::path p = path;
  std::error_code ec;
  if (!follow_links(p)) { error = "cannot follow the link " + path; return false; }
  auto fail = [&](const char* what) {
    error = std::string(what) + " " + p.string() + ": " + std::strerror(errno);
    return false;
  };
  struct stat st {};
  const bool exists = stat(p.c_str(), &st) == 0;
  if (!exists && errno != ENOENT) return fail("cannot write");
  if (exists && S_ISDIR(st.st_mode)) { errno = EISDIR; return fail("cannot write"); }
  // A rename only needs access to the folder, so check the file itself.
  if (exists && access(p.c_str(), W_OK) != 0) return fail("cannot write");
  if (exists && !S_ISREG(st.st_mode)) return write_in_place(p, data, false, error, before_replace);
  if (exists && st.st_nlink > 1) return write_in_place(p, data, true, error, before_replace);  // keep its other names in step
  if (!exists && p.has_parent_path()) fs::create_directories(p.parent_path(), ec);

  // Write a new file next to it, then swap it in: a failure leaves the old one untouched.
  std::random_device rnd;
  fs::path tmp;
  int fd = -1;
  for (int tries = 0; fd < 0 && tries < 10; ++tries) {
    tmp = p.parent_path() / (".serane-tmp-" + std::to_string(rnd()));
    fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, exists ? 0600 : 0666);
    if (fd < 0 && errno != EEXIST) break;
  }
  if (fd < 0) return exists && (errno == EACCES || errno == EPERM) ? write_in_place(p, data, true, error, before_replace) : fail("cannot write");
  if (exists) {
    const int from = open(p.c_str(), O_RDONLY | O_CLOEXEC);
    const bool copied = from >= 0 && copy_metadata(from, fd, st);
    if (from >= 0) close(from);
    if (!copied) {
      close(fd);
      unlink(tmp.c_str());
      return write_in_place(p, data, true, error, before_replace);
    }
  }
  bool ok = write_fd_all(fd, data) && sync_fd(fd);
  int why = errno;
  if (close(fd) != 0 && ok) {
    ok = false;
    why = errno;
  }
  if (ok && before_replace && !(error = before_replace()).empty()) {
    unlink(tmp.c_str());
    return false;
  }
  if (ok && rename(tmp.c_str(), p.c_str()) != 0) {
    ok = false;
    why = errno;
  }
  if (ok) return true;
  unlink(tmp.c_str());
  errno = why;
  return fail("write failed for");
}

bool current_text(const std::string& abs_path, std::string& out) {
  std::string error;
  return read_all(abs_path, out, error);
}

}  // namespace ax
