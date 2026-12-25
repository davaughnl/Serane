// Which paths hold secrets or lie outside the workspace, for approvals.
#include "path_policy.hpp"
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
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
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

std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// Files and folders that usually hold credentials. Compared in lower case:
// macOS file systems usually ignore case.
bool secret_name(const fs::path& p) {
  static const std::set<std::string> dirs = {".ssh", ".aws", ".gnupg", ".kube", ".azure", ".docker"};
  static const std::set<std::string> files = {
      ".env", ".envrc", ".netrc", "_netrc", ".pgpass", ".npmrc", ".pypirc", ".git-credentials", ".htpasswd",
      "credentials", "credentials.json", "chatgpt.json", "id_rsa", "id_dsa", "id_ecdsa", "id_ed25519"};
  static const std::set<std::string> exts = {".pem", ".key", ".p12", ".pfx", ".jks", ".keystore", ".kdbx"};
  std::string parent;
  for (const auto& part : p) {
    const std::string dir = lower(part.string());
    if (dirs.count(dir) || (parent == ".serane" && (dir == "sessions" || dir == "undo" || dir == "keys.json"))) return true;  // saved conversations, files and API keys
    parent = dir;
  }
  const std::string name = lower(p.filename().string());
  if (files.count(name) || exts.count(fs::path(name).extension().string())) return true;
  if (name.rfind(".env.", 0) != 0) return false;
  const std::string kind = fs::path(name).extension().string();
  return kind != ".example" && kind != ".sample" && kind != ".template" && kind != ".dist";
}

// Whether `real`, with symlinks followed, is in a folder of downloaded dependency or toolchain source.
bool dependency_source(const fs::path& real) {
  const char* home = std::getenv("HOME");
  if (!home || home[0] != '/') return false;
  std::error_code ec;
  const fs::path h = fs::canonical(home, ec);
  if (ec) return false;
  for (const char* d : {".cargo/registry/src", ".rustup/toolchains", "go/pkg/mod"}) {
    const fs::path dir = h / d;
    if (std::mismatch(dir.begin(), dir.end(), real.begin(), real.end()).first == dir.end()) return true;
  }
  return false;
}

// Whether `real` is in the user's home folder, in a hidden folder or file there or in ~/Library,
// where settings, history, cookies and tokens are kept.
bool private_home_file(const fs::path& real) {
  const char* home = std::getenv("HOME");
  if (!home || home[0] != '/') return true;
  std::error_code ec;
  const fs::path h = fs::weakly_canonical(home, ec);
  if (ec) return true;
  if (std::mismatch(h.begin(), h.end(), real.begin(), real.end()).first != h.end()) return false;
  const fs::path rel = real.lexically_relative(h);
  if (rel.empty() || rel == ".") return false;
  for (const auto& part : rel) {
    const std::string name = part.string();
    if (!name.empty() && name[0] == '.' && name != "." && name != "..") return true;
  }
  return lower(rel.begin()->string()) == "library";
}

}  // namespace

// Whether reading `p` needs approval: a secret file, or anything outside cwd once
// symlinks are followed, except dependency source if `dependencies` is set. With `outside`,
// paths outside cwd are fine too, except private files in the home folder. `p` is used as
// given, because the OS follows a symlink before it applies "..". With must_exist, a path
// that isn't there never asks.
namespace {
// weakly_canonical readlinks every path component; search checks every file in a folder, so cache
// folder canonicalizations, validated by the folder's stamp (a retargeted link moves it).
fs::path canonical_folder(const fs::path& dir, std::error_code& ec) {
  struct Entry { int64_t mtime_ns, ctime_ns; uint64_t inode, device; fs::path real; };
  static std::mutex mu;
  static std::map<std::string, Entry> cache;
  struct stat st {};
  if (lstat(dir.c_str(), &st) != 0) return fs::weakly_canonical(dir, ec);
#if defined(__APPLE__)
  const int64_t mtime = static_cast<int64_t>(st.st_mtimespec.tv_sec) * 1000000000 + st.st_mtimespec.tv_nsec;
  const int64_t ctime = static_cast<int64_t>(st.st_ctimespec.tv_sec) * 1000000000 + st.st_ctimespec.tv_nsec;
#else
  const int64_t mtime = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
  const int64_t ctime = static_cast<int64_t>(st.st_ctim.tv_sec) * 1000000000 + st.st_ctim.tv_nsec;
#endif
  std::lock_guard<std::mutex> lock(mu);
  const auto it = cache.find(dir.string());
  if (it != cache.end() && it->second.mtime_ns == mtime && it->second.ctime_ns == ctime &&
      it->second.inode == static_cast<uint64_t>(st.st_ino) && it->second.device == static_cast<uint64_t>(st.st_dev))
    return it->second.real;
  fs::path real = fs::weakly_canonical(dir, ec);
  if (!ec) {
    if (cache.size() >= 4096) cache.clear();
    cache[dir.string()] = {mtime, ctime, static_cast<uint64_t>(st.st_ino), static_cast<uint64_t>(st.st_dev), real};
  }
  return real;
}
}  // namespace

bool sensitive_path(const fs::path& p, const std::string& cwd, bool must_exist, const std::string& log_dir,
                    bool dependencies, bool outside) {
  std::error_code ec;
  const fs::path root = canonical_folder(cwd.empty() ? fs::current_path() : fs::path(cwd), ec);
  if (ec) return true;
  const fs::path full = p.is_absolute() ? p : root / p;
  if (full == "/dev/null") return false;
  const fs::file_status status = fs::symlink_status(full, ec);
  if (status.type() == fs::file_type::not_found) return !must_exist && secret_name(p);
  // A regular file or folder resolves through its folder; a link must be followed itself.
  const fs::path real = (status.type() == fs::file_type::regular || status.type() == fs::file_type::directory) &&
                                full.filename() != "." && full.filename() != ".."
                            ? canonical_folder(full.parent_path(), ec) / full.filename()
                            : fs::weakly_canonical(full, ec);
  // Checked on the real path, so a link put in log_dir leads nowhere new.
  if (!ec && !log_dir.empty() && real.parent_path() == log_dir) return false;
  if (ec || secret_name(full) || secret_name(real)) return true;
  if (dependencies && dependency_source(real)) return false;
  const auto mismatch = std::mismatch(root.begin(), root.end(), real.begin(), real.end());
  if (mismatch.first == root.end()) return false;
  return !outside || private_home_file(real);
}

bool sensitive_folder(const fs::path& abs_dir, const std::string& cwd) {
  std::error_code ec;
  const fs::path root = canonical_folder(cwd.empty() ? fs::current_path() : fs::path(cwd), ec);
  if (ec) return true;
  const fs::path real = canonical_folder(abs_dir, ec);
  if (ec || secret_name(abs_dir / "x") || secret_name(real / "x")) return true;
  if (lower(abs_dir.filename().string()) == ".serane" || lower(real.filename().string()) == ".serane") return true;
  const auto mismatch = std::mismatch(root.begin(), root.end(), real.begin(), real.end());
  return mismatch.first != root.end();
}

bool secret_file_name(const std::string& parent_name, const std::string& name) {
  return secret_name(fs::path(parent_name) / name);
}

// Whether "always" may cover writing to `path`: an ordinary file in cwd once symlinks are followed,
// whether or not it exists yet. Not secrets, and nothing hidden, since hidden files often hold settings
// that run commands (.git/hooks, .mcp.json, .vscode, .husky).
namespace {

bool inside(const fs::path& p, const fs::path& dir) {
  return std::mismatch(dir.begin(), dir.end(), p.begin(), p.end()).first == dir.end();
}

// The workspace's real path, if changes in it can be left to undo: not the home folder or one that holds it,
// since much of a home folder can run programs or hold credentials, hidden or not, and not inside .git or .serane.
bool changeable_root(const std::string& cwd, fs::path& root) {
  std::error_code ec;
  root = fs::canonical(cwd.empty() ? fs::current_path() : fs::path(cwd), ec);
  if (ec) return false;
  if (const char* home = std::getenv("HOME"); home && *home) {
    const fs::path h = fs::weakly_canonical(home, ec);
    if (ec || inside(h, root)) return false;
  }
  for (const auto& part : root) {  // for when serane runs in one of these
    const std::string name = lower(part.string());
    if (name == ".git" || name == ".serane") return false;
  }
  return true;
}

// Nothing hidden: hidden files often hold settings that run commands (.git/hooks, .mcp.json, .vscode, .husky).
bool unhidden(const fs::path& real, const fs::path& root) {
  for (const auto& part : real.lexically_relative(root))
    if (part.string()[0] == '.') return false;
  return true;
}

}  // namespace

bool ordinary_write(const std::string& path, const std::string& cwd) {
  if (path.empty()) return false;
  fs::path root;
  if (!changeable_root(cwd, root)) return false;
  std::error_code ec;
  fs::path target = path;
  if (!follow_links(target)) return false;
  const fs::path real = fs::weakly_canonical(target, ec);
  if (ec || secret_name(path) || secret_name(real)) return false;
  if (!inside(real, root) || !unhidden(real, root)) return false;

  struct stat st {};
  if (stat(real.c_str(), &st) != 0) return errno == ENOENT;
  return S_ISREG(st.st_mode) && st.st_nlink == 1;  // another name for it could be anywhere
}

bool removable_path(const std::string& path, const std::string& cwd) {
  if (path.empty() || path[0] == '~') return false;
  fs::path root;
  if (!changeable_root(cwd, root)) return false;
  const fs::path given = fs::path(path).is_absolute() ? fs::path(path) : root / path;
  const fs::path normal = given.lexically_normal();
  if (normal.filename().empty() || normal.filename() == "." || normal.filename() == "..") return false;
  // The entry itself, not where a link at the end leads: removing or renaming a link leaves its target alone.
  std::error_code ec;
  const fs::path real = fs::weakly_canonical(normal.parent_path(), ec) / normal.filename();
  if (ec || real == root || !inside(real, root) || !unhidden(real, root)) return false;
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
  if (const char* t = std::getenv("TMPDIR"); t && t[0] == '/') dirs.push_back(t);
  for (const std::string& d : dirs) {
    const fs::path dir = fs::weakly_canonical(d, ec);
    if (!ec && real != dir && inside(real, dir)) return true;
  }
  return false;
}

bool sensitive_file(const std::string& path, const std::string& cwd) { return sensitive_path(path, cwd, true, "", false); }

}  // namespace ax
