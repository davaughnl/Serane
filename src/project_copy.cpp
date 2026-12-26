#include "project_copy.hpp"

#include <unistd.h>
#ifdef __APPLE__
#include <copyfile.h>
#endif

#include <algorithm>
#include <fstream>
#include <set>

#include "digest.hpp"
#include "file_io.hpp"
#include "run_process.hpp"
#include "shell_policy.hpp"
#include "util.hpp"

namespace ax {
namespace {

namespace fs = std::filesystem;

constexpr size_t kMaxFiles = 200000;
constexpr uintmax_t kMaxBytes = 4ull << 30;
constexpr long kGitTimeout = 120000;

// Our own git commands: no hooks, network or helpers, but cloning from this disk is allowed.
bool git(const std::vector<std::string>& args, const std::string& cwd, std::string& out, std::string& error,
         const std::atomic<bool>* cancel = nullptr) {
  EnvList env = git_safe_env();
  for (auto& [name, value] : env)
    if (name == "GIT_ALLOW_PROTOCOL") value = "file";
  std::vector<std::string> argv = {"git"};
  argv.insert(argv.end(), args.begin(), args.end());
  out.clear();
  // Collected here, because run_process keeps only the ends of long output.
  const auto r = run_process(argv, cwd, kGitTimeout, cancel, env, [&](auto chunk) { return out += chunk, true; }, true);
  if (r.code == 0 && !r.timed_out && !r.interrupted) return true;
  error = r.interrupted ? "cancelled" : "git " + args[0] + " failed" + (r.timed_out ? " (too slow)" : "");
  if (!r.interrupted) error += !r.spawn_error.empty() ? ": " + r.spawn_error : out.empty() ? "" : ": " + out.substr(0, 300);
  while (!error.empty() && error.back() == '\n') error.pop_back();
  return false;
}

bool fail(std::string& error, std::string why) {
  error = std::move(why);
  return false;
}

// Tracked files and untracked ones that aren't ignored.
bool list_files(const std::string& repository, std::set<std::string>& files, std::string& error,
                const std::atomic<bool>* cancel = nullptr) {
  std::string out;
  if (!git({"ls-files", "-z", "--cached", "--others", "--exclude-standard"}, repository, out, error, cancel))
    return false;
  for (size_t at = 0; at < out.size();) {
    const size_t end = std::min(out.find('\0', at), out.size());
    if (end > at) files.insert(out.substr(at, end - at));
    at = end + 1;
  }
  return true;
}

bool digest_file(const fs::path& path, std::string& out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  Sha256 sum;
  std::string chunk(1 << 16, '\0');
  while (in.read(chunk.data(), static_cast<std::streamsize>(chunk.size())) || in.gcount() > 0)
    sum.update(std::string_view(chunk.data(), static_cast<size_t>(in.gcount())));
  if (in.bad()) return false;
  out = sum.finish();
  return true;
}

bool clone_file(const fs::path& from, const fs::path& to) {
#ifdef __APPLE__
  return ::copyfile(from.c_str(), to.c_str(), nullptr, COPYFILE_CLONE | COPYFILE_NOFOLLOW) == 0;  // shares APFS blocks
#else
  std::error_code ec;
  return fs::copy_file(from, to, ec) && !ec;
#endif
}

}  // namespace

ProjectCopy::~ProjectCopy() {
  std::error_code ec;
  if (!temp_.empty()) fs::remove_all(temp_, ec);
}

bool ProjectCopy::create(const std::string& cwd, const std::atomic<bool>& cancel, std::string& error) {
  std::string out, ignored;
  if (!git({"rev-parse", "--show-toplevel"}, cwd, out, ignored, &cancel))
    return fail(error, "it needs a git repository: the agent works in a private copy made from one, and " + cwd +
                " isn't in any");
  while (!out.empty() && out.back() == '\n') out.pop_back();
  std::error_code ec;
  root_ = fs::canonical(out, ec).string();
  const std::string here = fs::canonical(cwd, ec).string();
  if (ec || !text_path_inside(here, root_)) return fail(error, "can't find the repository " + cwd + " is in");
  std::set<std::string> files;
  if (!list_files(root_, files, error, &cancel)) return false;
  if (files.size() > kMaxFiles) return fail(error, "the repository has too many files to copy");

  std::string temp = (fs::temp_directory_path(ec) / "serane-task-XXXXXX").string();
  if (ec || !mkdtemp(temp.data())) return fail(error, "can't make a temporary folder");
  temp_ = fs::canonical(temp, ec).string();
  if (ec) return temp_ = temp, fail(error, "can't use the temporary folder");
  copy_ = temp_ + "/" + fs::path(root_).filename().string();
  // No checkout: that could run the user's filters, and the files are copied as they are anyway.
  // No origin: nothing can be pushed to the project.
  if (!git({"clone", "--quiet", "--shared", "--no-checkout", "--template=", "--", root_, copy_}, temp_, out, error,
           &cancel) ||
      !git({"remote", "remove", "origin"}, copy_, out, error, &cancel))
    return false;
  if (git({"rev-parse", "--verify", "--quiet", "HEAD"}, copy_, out, ignored, &cancel) &&
      !git({"read-tree", "HEAD"}, copy_, out, error, &cancel))
    return false;
  uintmax_t bytes = 0;
  for (const std::string& rel : files) {
    if (cancel.load()) return fail(error, "cancelled");
    const fs::path from = fs::path(root_) / rel, to = fs::path(copy_) / rel;
    const fs::file_status st = fs::symlink_status(from, ec);
    if (ec || (!fs::is_regular_file(st) && !fs::is_symlink(st))) continue;  // deleted, or a submodule
    fs::create_directories(to.parent_path(), ec);
    Entry entry;
    if (fs::is_symlink(st)) {
      const std::string target = fs::read_symlink(from, ec).string();
      // A link into the project must lead into the copy, or writing through it would change the project.
      fs::create_symlink(text_path_inside(target, root_) ? copy_ + target.substr(root_.size()) : target, to, ec);
    } else {
      bytes += fs::file_size(from, ec);
      if (bytes > kMaxBytes) return fail(error, "the repository's files are too big to copy (over 4 GB)");
      if (!clone_file(from, to) || !digest_file(to, entry.digest)) return fail(error, "can't copy " + rel);
      entry.size = fs::file_size(to, ec);
      entry.time = fs::last_write_time(to, ec);
    }
    entries_[rel] = std::move(entry);
  }
  cwd_ = copy_ + here.substr(root_.size());
  fs::create_directories(cwd_, ec);
  return true;
}

bool ProjectCopy::same_as_copied(const std::string& rel, const fs::path& now) const {
  std::error_code ec;
  const fs::file_status st = fs::symlink_status(now, ec);
  const auto it = entries_.find(rel);
  if (it == entries_.end()) return !fs::exists(st);
  if (!fs::is_regular_file(st)) return it->second.digest.empty() && fs::is_symlink(st);
  std::string digest;
  return digest_file(now, digest) && digest == it->second.digest;
}

bool ProjectCopy::changes(const std::vector<std::string>& files, std::vector<Change>& in,
                          std::vector<std::string>& outside, std::string& error) const {
  std::set<std::string> all;
  if (!list_files(copy_, all, error)) return false;
  for (const auto& [rel, entry] : entries_) all.insert(rel);
  std::error_code ec;
  // A file the task names counts even if git ignores it.
  for (const std::string& file : files)
    if (file.size() > root_.size() && fs::is_regular_file(fs::symlink_status(copy_ + file.substr(root_.size()), ec)))
      all.insert(file.substr(root_.size() + 1));

  for (const std::string& rel : all) {
    const fs::path now = fs::path(copy_) / rel;
    const std::string path = root_ + "/" + rel;
    const fs::file_status st = fs::symlink_status(now, ec);
    if (std::none_of(files.begin(), files.end(), [&](const std::string& f) { return text_path_inside(path, f); })) {
      // Only listed, so size and time are enough.
      const auto entry = entries_.find(rel);
      const bool changed = entry == entries_.end() ? fs::exists(st)
                           : entry->second.digest.empty() ? !fs::is_symlink(st)
                           : !fs::is_regular_file(st) || fs::file_size(now, ec) != entry->second.size ||
                                 fs::last_write_time(now, ec) != entry->second.time;
      if (changed) outside.push_back(rel);
      continue;
    }
    if (same_as_copied(rel, now)) continue;
    Change change;
    change.path = path;
    if (!fs::exists(st)) {
      change.deleted = true;
    } else if (!fs::is_regular_file(st) || fs::weakly_canonical(now, ec).string() != now.string()) {
      change.problem = "it isn't an ordinary file any more";
    } else {
      std::string why;
      if (!read_all(now, change.content, why)) change.problem = why;
      change.executable = (st.permissions() & fs::perms::owner_exec) != fs::perms::none;
    }
    in.push_back(std::move(change));
  }
  return true;
}

bool ProjectCopy::take_back(const Change& change, std::string& error) const {
  std::error_code ec;
  if (!change.problem.empty()) return fail(error, change.problem);
  if (fs::weakly_canonical(change.path, ec).string() != change.path || ec) return fail(error, "a link leads somewhere else");
  if (!same_as_copied(change.path.substr(root_.size() + 1), change.path))
    return fail(error, "it changed in the project meanwhile");
  if (change.deleted) {
    if (fs::remove(change.path, ec) && !ec) return true;
    return fail(error, "can't delete it");
  }
  if (!write_all(change.path, change.content, error)) return false;
  if (change.executable)
    fs::permissions(change.path, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add, ec);
  return true;
}

}  // namespace ax
