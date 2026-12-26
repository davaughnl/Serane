// Every decision is made on the path with symlinks followed, and errs towards asking.
#include "path_policy.hpp"

#include <sys/stat.h>

#include <array>
#include <cerrno>
#include <map>
#include <mutex>
#include <set>
#include <vector>

#include "file_io.hpp"
#include "util.hpp"

namespace fs = std::filesystem;

namespace ax {
namespace {

// Files and folders that usually hold credentials. Compared in lower case: macOS usually ignores case.
bool secret_name(const fs::path& p) {
  static const std::set<std::string> dirs = {".ssh", ".aws", ".gnupg", ".kube", ".azure", ".docker"};
  static const std::set<std::string> files = {
      ".env",   ".envrc",   ".netrc",      "_netrc",           ".pgpass",      ".npmrc",
      ".pypirc", ".git-credentials", ".htpasswd", "credentials", "credentials.json", "chatgpt.json",
      "id_rsa", "id_dsa",   "id_ecdsa",    "id_ed25519"};
  static const std::set<std::string> extensions = {".pem", ".key", ".p12", ".pfx", ".jks", ".keystore", ".kdbx"};
  static const std::set<std::string> env_samples = {".example", ".sample", ".template", ".dist"};
  std::string parent;
  for (const auto& part : p) {
    const std::string dir = lowered(part.string());
    // .serane holds saved conversations, files and API keys.
    if (dirs.count(dir) || (parent == ".serane" && (dir == "sessions" || dir == "undo" || dir == "keys.json")))
      return true;
    parent = dir;
  }
  const std::string name = lowered(p.filename().string());
  const std::string extension = fs::path(name).extension().string();
  if (files.count(name) || extensions.count(extension)) return true;
  return name.starts_with(".env.") && !env_samples.count(extension);
}

// Whether `real` is in a folder of downloaded dependency or toolchain source.
bool dependency_source(const fs::path& real) {
  const std::string home = env_value("HOME");
  if (!home.starts_with('/')) return false;
  std::error_code ec;
  const fs::path base = fs::canonical(home, ec);
  if (ec) return false;
  for (const char* dir : {".cargo/registry/src", ".rustup/toolchains", "go/pkg/mod"})
    if (path_inside(real, base / dir)) return true;
  return false;
}

// Whether `real` is in a hidden folder or file of the home folder, or in ~/Library, where settings,
// history, cookies and tokens are kept.
bool private_home_file(const fs::path& real) {
  const std::string home = env_value("HOME");
  if (!home.starts_with('/')) return true;
  std::error_code ec;
  const fs::path base = fs::weakly_canonical(home, ec);
  if (ec) return true;
  if (!path_inside(real, base)) return false;
  const fs::path relative = real.lexically_relative(base);
  if (relative.empty() || relative == ".") return false;
  for (const auto& part : relative) {
    const std::string name = part.string();
    if (name.starts_with('.') && name != "." && name != "..") return true;
  }
  return lowered(relative.begin()->string()) == "library";
}

// weakly_canonical reads every path component and search checks every file in a folder, so folders are
// cached, and validated by their stamp (a retargeted link moves it).
fs::path canonical_folder(const fs::path& dir, std::error_code& ec) {
  using Stamp = std::array<uint64_t, 4>;  // mtime, ctime, inode, device
  static std::mutex mu;
  static std::map<std::string, std::pair<Stamp, fs::path>> cache;
  struct stat st {};
  if (lstat(dir.c_str(), &st) != 0) return fs::weakly_canonical(dir, ec);
#ifdef __APPLE__
  const timespec &modified = st.st_mtimespec, &changed = st.st_ctimespec;
#else
  const timespec &modified = st.st_mtim, &changed = st.st_ctim;
#endif
  auto nanos = [](const timespec& t) { return static_cast<uint64_t>(t.tv_sec) * 1000000000 + t.tv_nsec; };
  const Stamp stamp{nanos(modified), nanos(changed), static_cast<uint64_t>(st.st_ino),
                    static_cast<uint64_t>(st.st_dev)};
  std::lock_guard lock(mu);
  const auto it = cache.find(dir.string());
  if (it != cache.end() && it->second.first == stamp) return it->second.second;
  fs::path real = fs::weakly_canonical(dir, ec);
  if (!ec) {
    if (cache.size() >= 4096) cache.clear();
    cache[dir.string()] = {stamp, real};
  }
  return real;
}

fs::path workspace_root(const std::string& cwd) { return cwd.empty() ? fs::current_path() : fs::path(cwd); }

// The workspace's real path, if changes in it can be left to undo: not the home folder or one that holds it,
// since much of a home folder can run programs or hold credentials, and not inside .git or .serane.
bool changeable_root(const std::string& cwd, fs::path& root) {
  std::error_code ec;
  root = fs::canonical(workspace_root(cwd), ec);
  if (ec) return false;
  if (const std::string home = env_value("HOME"); !home.empty()) {
    const fs::path real_home = fs::weakly_canonical(home, ec);
    if (ec || path_inside(real_home, root)) return false;
  }
  for (const auto& part : root) {  // for when serane runs in one of these
    const std::string name = lowered(part.string());
    if (name == ".git" || name == ".serane") return false;
  }
  return true;
}

// Nothing hidden: hidden files often hold settings that run commands (.git/hooks, .mcp.json, .vscode, .husky).
bool unhidden(const fs::path& real, const fs::path& root) {
  for (const auto& part : real.lexically_relative(root))
    if (part.string().starts_with('.')) return false;
  return true;
}

}  // namespace

bool sensitive_path(const fs::path& p, const std::string& cwd, bool must_exist, const std::string& log_dir,
                    bool dependencies, bool outside) {
  std::error_code ec;
  const fs::path root = canonical_folder(workspace_root(cwd), ec);
  if (ec) return true;
  // Used as given, because the OS follows a symlink before it applies "..".
  const fs::path full = p.is_absolute() ? p : root / p;
  if (full == "/dev/null") return false;
  const auto type = fs::symlink_status(full, ec).type();
  if (type == fs::file_type::not_found) return !must_exist && secret_name(p);
  // A regular file or folder resolves through its folder; a link must be followed itself.
  const bool plain = (type == fs::file_type::regular || type == fs::file_type::directory) &&
                     full.filename() != "." && full.filename() != "..";
  const fs::path real = plain ? canonical_folder(full.parent_path(), ec) / full.filename()
                              : fs::weakly_canonical(full, ec);
  // Checked on the real path, so a link put in log_dir leads nowhere new.
  if (!ec && !log_dir.empty() && real.parent_path() == log_dir) return false;
  if (ec || secret_name(full) || secret_name(real)) return true;
  if ((dependencies && dependency_source(real)) || path_inside(real, root)) return false;
  return !outside || private_home_file(real);
}

bool sensitive_folder(const fs::path& abs_dir, const std::string& cwd) {
  std::error_code ec;
  const fs::path root = canonical_folder(workspace_root(cwd), ec);
  if (ec) return true;
  const fs::path real = canonical_folder(abs_dir, ec);
  if (ec || secret_name(abs_dir / "x") || secret_name(real / "x")) return true;
  if (lowered(abs_dir.filename().string()) == ".serane" || lowered(real.filename().string()) == ".serane") return true;
  return !path_inside(real, root);
}

bool secret_file_name(const std::string& parent_name, const std::string& name) {
  return secret_name(fs::path(parent_name) / name);
}

bool ordinary_write(const std::string& path, const std::string& cwd) {
  fs::path root;
  if (path.empty() || !changeable_root(cwd, root)) return false;
  std::error_code ec;
  fs::path target = path;
  if (!follow_links(target)) return false;
  const fs::path real = fs::weakly_canonical(target, ec);
  if (ec || secret_name(path) || secret_name(real)) return false;
  if (!path_inside(real, root) || !unhidden(real, root)) return false;
  struct stat st {};
  if (stat(real.c_str(), &st) != 0) return errno == ENOENT;
  return S_ISREG(st.st_mode) && st.st_nlink == 1;  // another name for it could be anywhere
}

bool removable_path(const std::string& path, const std::string& cwd) {
  fs::path root;
  if (path.empty() || path[0] == '~' || !changeable_root(cwd, root)) return false;
  const fs::path given = fs::path(path).is_absolute() ? fs::path(path) : root / path;
  const fs::path normal = given.lexically_normal();
  if (normal.filename().empty() || normal.filename() == "." || normal.filename() == "..") return false;
  // The entry itself, not where a link at the end leads: removing or renaming a link leaves its target alone.
  std::error_code ec;
  const fs::path real = fs::weakly_canonical(normal.parent_path(), ec) / normal.filename();
  if (ec || real == root || !path_inside(real, root) || !unhidden(real, root)) return false;
  return !secret_name(given) && !secret_name(real);
}

bool temp_path(const std::string& path) {
  if (path.empty() || path[0] != '/') return false;
  std::error_code ec;
  fs::path target = path;
  if (!follow_links(target)) return false;
  const fs::path real = fs::weakly_canonical(target, ec);
  if (ec || secret_name(real)) return false;
  std::vector<std::string> dirs = {"/tmp", "/private/tmp"};
  if (const std::string tmpdir = env_value("TMPDIR"); tmpdir.starts_with('/')) dirs.push_back(tmpdir);
  for (const std::string& d : dirs) {
    const fs::path dir = fs::weakly_canonical(d, ec);
    if (!ec && real != dir && path_inside(real, dir)) return true;
  }
  return false;
}

bool sensitive_file(const std::string& path, const std::string& cwd) {
  return sensitive_path(path, cwd, true, "", false);
}

}  // namespace ax
