// A file is replaced by renaming a complete new one over it; where that would lose something (other
// names, a special file, metadata that can't be copied), it is overwritten in place instead.
#include "file_io.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <copyfile.h>
#else
#include <sys/xattr.h>
#endif
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>

namespace fs = std::filesystem;

namespace ax {

bool try_read_text(const fs::path& p, std::string& out) {
  std::ifstream f(p, std::ios::binary);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  out = std::move(ss).str();
  return true;
}

std::string read_text_or_empty(const fs::path& p) {
  std::string out;
  try_read_text(p, out);
  return out;
}

bool read_all(const fs::path& p, std::string& out, std::string& error) {
  constexpr size_t kMaxBytes = 16 << 20;
  std::error_code ec;
  if (!fs::exists(p, ec)) error = "file not found: " + p.string();
  else if (fs::is_directory(p, ec)) error = p.string() + " is a directory (use bash ls)";
  else if (!fs::is_regular_file(p, ec)) error = p.string() + " is not a regular file";  // a pipe would block
  else if (const auto size = fs::file_size(p, ec); !ec && size > kMaxBytes)
    error = "file too large (" + std::to_string(size) + " bytes)";
  else if (!try_read_text(p, out)) error = "cannot open " + p.string();
  else return true;
  return false;
}

bool current_text(const std::string& abs_path, std::string& out) {
  std::string error;
  return read_all(abs_path, out, error);
}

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

bool write_fd(int fd, std::string_view data) {
  while (!data.empty()) {
    const ssize_t n = write(fd, data.data(), data.size());
    if (n > 0) data.remove_prefix(static_cast<size_t>(n));
    else if (n == 0) { errno = EIO; return false; }
    else if (errno != EINTR) return false;
  }
  return true;
}

namespace {

// Some network filesystems can't sync; that isn't a failed write.
bool sync_fd(int fd) { return fsync(fd) == 0 || errno == EINVAL || errno == ENOTSUP; }

bool copy_owner(int to, const struct stat& st) {
  struct stat now {};
  if (fstat(to, &now) != 0) return false;
  return (now.st_uid == st.st_uid && now.st_gid == st.st_gid) || fchown(to, st.st_uid, st.st_gid) == 0;
}

#ifdef __APPLE__
bool copy_attributes(int from, int to) { return fcopyfile(from, to, nullptr, COPYFILE_ACL | COPYFILE_XATTR) == 0; }
#else
bool copy_attribute(int from, int to, const char* name) {
  const ssize_t len = fgetxattr(from, name, nullptr, 0);
  if (len < 0) return false;
  std::string value(static_cast<size_t>(len), '\0');
  if (fgetxattr(from, name, value.data(), value.size()) != len) return false;
  // New files usually get the right SELinux label by themselves.
  return fsetxattr(to, name, value.data(), value.size(), 0) == 0 || std::strcmp(name, "security.selinux") == 0;
}

// The extended attributes, which is also where Linux keeps ACLs.
bool copy_attributes(int from, int to) {
  const ssize_t size = flistxattr(from, nullptr, 0);
  if (size <= 0) return size == 0 || errno == ENOTSUP;
  std::string names(static_cast<size_t>(size), '\0');
  const ssize_t got = flistxattr(from, names.data(), names.size());
  if (got < 0) return false;
  names.resize(static_cast<size_t>(got));
  for (size_t pos = 0; pos < names.size(); pos += std::strlen(names.c_str() + pos) + 1)
    if (!copy_attribute(from, to, names.c_str() + pos)) return false;
  return true;
}
#endif

// Gives `to` the owner, permissions, ACL and extended attributes of `p`, which `st` describes.
bool copy_metadata(const fs::path& p, int to, const struct stat& st) {
  const int from = open(p.c_str(), O_RDONLY | O_CLOEXEC);
  if (from < 0) return false;
  const bool ok = copy_owner(to, st) && copy_attributes(from, to) &&
                  fchmod(to, st.st_mode & 07777) == 0;  // last: changing the owner can clear bits
  close(from);
  return ok;
}

// Nothing is cut off until all of the new content is written, and the old content is put back if that fails.
bool write_in_place(const fs::path& p, const std::string& data, bool regular, std::string& error,
                    const std::function<std::string()>& before_replace) {
  std::string old;
  if (regular && !read_all(p, old, error)) return false;  // couldn't be put back
  if (before_replace && !(error = before_replace()).empty()) return false;
  const int fd = open(p.c_str(), O_WRONLY | O_CLOEXEC);
  const auto fail = [&](const char* what) {
    error = what + p.string() + ": " + std::strerror(errno);
    return false;
  };
  if (fd < 0) return fail("cannot write ");
  const auto replace_content = [&](const std::string& content) {
    return write_fd(fd, content) &&
           (!regular || (ftruncate(fd, static_cast<off_t>(content.size())) == 0 && sync_fd(fd)));
  };
  bool ok = replace_content(data);
  if (!ok) {
    fail("write failed for ");
    if (regular) {
      const bool restored = lseek(fd, 0, SEEK_SET) == 0 && replace_content(old);
      error += restored ? " (its old content was kept)" : " (THE FILE MAY BE DAMAGED: its old content couldn't be put back)";
    }
  }
  if (close(fd) != 0 && ok) ok = fail("write failed for ");
  return ok;
}

// A new file next to `p` under a name not in use, or -1 with errno.
int create_beside(const fs::path& p, mode_t mode, fs::path& tmp) {
  std::random_device random;
  for (int tries = 0; tries < 10; ++tries) {
    tmp = p.parent_path() / (".serane-tmp-" + std::to_string(random()));
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd >= 0 || errno != EEXIST) return fd;
  }
  return -1;
}

// Writes, syncs and closes. False with the reason in errno.
bool fill_and_close(int fd, const std::string& data) {
  bool ok = write_fd(fd, data) && sync_fd(fd);
  int why = errno;
  if (close(fd) != 0 && ok) {
    ok = false;
    why = errno;
  }
  errno = why;
  return ok;
}

}  // namespace

bool write_all(const std::string& path, const std::string& data, std::string& error,
               const std::function<std::string()>& before_replace) {
  fs::path p = path;  // the file a symlink leads to, so the link is kept
  std::error_code ec;
  if (!follow_links(p)) {
    error = "cannot follow the link " + path;
    return false;
  }
  const auto fail = [&](const char* what) {
    error = std::string(what) + " " + p.string() + ": " + std::strerror(errno);
    return false;
  };
  const auto in_place = [&](bool regular) { return write_in_place(p, data, regular, error, before_replace); };
  struct stat st {};
  const bool exists = stat(p.c_str(), &st) == 0;
  if (!exists) {
    if (errno != ENOENT) return fail("cannot write");
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
  } else {
    if (S_ISDIR(st.st_mode)) {
      errno = EISDIR;
      return fail("cannot write");
    }
    // A rename only needs access to the folder, so check the file itself.
    if (access(p.c_str(), W_OK) != 0) return fail("cannot write");
    if (!S_ISREG(st.st_mode)) return in_place(false);
    if (st.st_nlink > 1) return in_place(true);  // keep its other names in step
  }

  // Write a new file next to it, then swap it in: a failure leaves the old one untouched.
  fs::path tmp;
  const int fd = create_beside(p, exists ? 0600 : 0666, tmp);
  if (fd < 0) return exists && (errno == EACCES || errno == EPERM) ? in_place(true) : fail("cannot write");
  if (exists && !copy_metadata(p, fd, st)) {
    close(fd);
    unlink(tmp.c_str());
    return in_place(true);
  }
  const bool written = fill_and_close(fd, data);
  int why = errno;
  if (written && before_replace && !(error = before_replace()).empty()) {
    unlink(tmp.c_str());
    return false;
  }
  if (written) {
    if (rename(tmp.c_str(), p.c_str()) == 0) return true;
    why = errno;
  }
  unlink(tmp.c_str());
  errno = why;
  return fail("write failed for");
}

}  // namespace ax
