#include "workspace.hpp"
#include "tools.hpp"
#include "digest.hpp"
#include "run_process.hpp"
#include "shell_policy.hpp"

#include <sys/stat.h>
#include <filesystem>
#include <fstream>
#include <chrono>
#include <set>

namespace fs = std::filesystem;
namespace ax {
namespace {
constexpr size_t kMaxGitFiles = 100000, kMaxWalkFiles = 20000;
constexpr long kSnapshotTimeoutMs = 5000;
bool skipped_dir(const std::string& name) {
  if (name.empty() || name[0] == '.') return true;
  static const std::set<std::string> heavy = {"node_modules", "target", "dist", "out", "__pycache__",
                                              "venv", "vendor", "Pods", "DerivedData"};
  return heavy.count(name) || name.rfind("build", 0) == 0 || name.rfind("cmake-build-", 0) == 0;
}

}

bool in_dependency_dir(const std::string& path) {
  static const std::set<std::string> kDirs = {"node_modules", "bower_components", ".venv", "venv", "__pycache__",
                                              "site-packages", ".tox", ".gradle", ".cache", ".git", "Pods",
                                              "DerivedData", "vendor"};
  for (const auto& part : fs::path(path).parent_path()) if (kDirs.count(part.string())) return true;
  return false;
}

namespace {
FileStamp to_stamp(const struct stat& st) {
  FileStamp s;
  s.mode = static_cast<uint32_t>(st.st_mode);
#if defined(__APPLE__)
  s.mtime_ns = static_cast<int64_t>(st.st_mtimespec.tv_sec) * 1000000000 + st.st_mtimespec.tv_nsec;
#else
  s.mtime_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
#endif
  s.size = static_cast<int64_t>(st.st_size);
#if defined(__APPLE__)
  s.ctime_ns = static_cast<int64_t>(st.st_ctimespec.tv_sec) * 1000000000 + st.st_ctimespec.tv_nsec;
#else
  s.ctime_ns = static_cast<int64_t>(st.st_ctim.tv_sec) * 1000000000 + st.st_ctim.tv_nsec;
#endif
  s.inode = static_cast<uint64_t>(st.st_ino);
  s.device = static_cast<uint64_t>(st.st_dev);
  return s;
}

}  // namespace

void add_to_snapshot(Snapshot& snap, const std::string& cwd, std::string rel) {
  struct stat st {};
  if (lstat((fs::path(cwd) / rel).c_str(), &st) != 0) return;
  if (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) snap.files.insert_or_assign(std::move(rel), to_stamp(st));
}

FileStamp stamp_of(const std::string& abs_path) {
  struct stat st {};
  if (stat(abs_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return {};
  return to_stamp(st);
}

std::string file_digest(const std::string& path) {
  const FileStamp before = stamp_of(path);
  if (before.size < 0 || before.size > (16 << 20)) return "";
  std::ifstream in(path, std::ios::binary);
  if (!in) return "";
  Sha256 digest;
  char buffer[8192];
  int64_t count = 0;
  while (in.read(buffer, sizeof buffer) || in.gcount()) {
    count += in.gcount();
    if (count > before.size) return "";
    digest.update(std::string_view(buffer, static_cast<size_t>(in.gcount())));
  }
  if (!in.eof() || count != before.size || stamp_of(path) != before) return "";
  return digest.finish();
}

Snapshot take_snapshot(const std::string& cwd, const std::atomic<bool>* cancel) {
  Snapshot snap;
  auto failed = [](std::string why) {
    Snapshot none;
    none.problem = std::move(why);
    return none;
  };
  // Read the list as it arrives: in a large repository it is bigger than the capture limit.
  std::string partial;  // a path split between two chunks
  size_t count = 0;
  ProcResult r = run_process({"git", "-C", cwd, "ls-files", "-z", "-co", "--exclude-standard"}, cwd,
                             kSnapshotTimeoutMs, cancel, git_safe_env(), [&](std::string_view chunk) {
                               for (;;) {
                                 size_t end = chunk.find('\0');
                                 partial.append(chunk.substr(0, end));
                                 if (end == std::string_view::npos) return true;
                                 if (++count > kMaxGitFiles) return false;
                                 add_to_snapshot(snap, cwd, std::move(partial));
                                 partial.clear();
                                 chunk.remove_prefix(end + 1);
                               }
                             });
  if (count > kMaxGitFiles) return failed("there are more than " + std::to_string(kMaxGitFiles) + " files");
  if (r.timed_out) return failed("listing the files took too long");
  if (r.interrupted) return failed("listing the files was cancelled");
  if (r.spawn_error.empty() && r.code == 0) {
    snap.ok = snap.git = true;
    return snap;
  }
  snap.files.clear();

  // Not a git repository: bounded walk.
  std::error_code ec;
  fs::recursive_directory_iterator it(cwd, fs::directory_options::skip_permission_denied, ec), end;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kSnapshotTimeoutMs);
  for (; !ec && it != end; it.increment(ec)) {
    if (cancel && cancel->load()) return failed("listing the files was cancelled");
    if (std::chrono::steady_clock::now() >= deadline) return failed("listing the files took too long");
    const fs::directory_entry& e = *it;
    std::string name = e.path().filename().string();
    std::error_code ec2;
    if (e.symlink_status(ec2).type() == fs::file_type::directory) {
      if (skipped_dir(name)) it.disable_recursion_pending();
      continue;
    }
    if (name == ".DS_Store") continue;
    if (snap.files.size() >= kMaxWalkFiles)
      return failed("there are more than " + std::to_string(kMaxWalkFiles) + " files and git can't list them");
    add_to_snapshot(snap, cwd, e.path().lexically_relative(cwd).string());
  }
  if (ec) return failed("the folder can't be read: " + ec.message());
  snap.ok = true;
  return snap;
}

ChangeSet diff_snapshots(const Snapshot& before, const Snapshot& after) {
  ChangeSet cs;
  for (const auto& [path, st] : after.files) {
    auto it = before.files.find(path);
    if (it == before.files.end()) cs.created.push_back(path);
    else if (it->second != st) cs.modified.push_back(path);
  }
  for (const auto& [path, st] : before.files)
    if (!after.files.count(path)) cs.deleted.push_back(path);
  return cs;
}

std::string relative_path(const std::string& cwd, const std::string& abs_path) {
  std::string r = fs::path(abs_path).lexically_relative(cwd).string();
  return r.empty() || r.rfind("..", 0) == 0 ? abs_path : r;
}

}  // namespace ax
