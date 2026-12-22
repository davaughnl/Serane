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

namespace ax {
namespace {

namespace fs = std::filesystem;

constexpr size_t kMaxFiles = 200000;
constexpr uintmax_t kMaxBytes = 4ull << 30;
constexpr long kGitTimeout = 120000;

// Our own git commands: no hooks, network or helpers, but a clone from this disk is allowed.
bool git(const std::vector<std::string>& args, const std::string& cwd, std::string& out, std::string& error,
         const std::atomic<bool>* cancel = nullptr) {
  EnvList env = git_safe_env();
  for (auto& [name, value] : env)
    if (name == "GIT_ALLOW_PROTOCOL") value = "file";
  std::vector<std::string> argv = {"git"};
  argv.insert(argv.end(), args.begin(), args.end());
  out.clear();
  // Collected here, because run_process keeps only the ends of long output.
  const ProcResult r = run_process(argv, cwd, kGitTimeout, cancel, env, [&](std::string_view s) { out += s; return true; }, true);
  if (r.code == 0 && !r.timed_out && !r.interrupted) return true;
  error = r.interrupted ? "cancelled" : "git " + args[0] + " failed" + (r.timed_out ? " (too slow)" : "") +
                                            (r.spawn_error.empty() ? out.empty() ? "" : ": " + out.substr(0, 300) : ": " + r.spawn_error);
  while (!error.empty() && error.back() == '\n') error.pop_back();
  return false;
}

std::set<std::string> split_nul(const std::string& text) {
  std::set<std::string> out;
  for (size_t at = 0; at < text.size();) {
    const size_t end = std::min(text.find('\0', at), text.size());
    if (end > at) out.insert(text.substr(at, end - at));
    at = end + 1;
  }
  return out;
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
  return ::copyfile(from.c_str(), to.c_str(), nullptr, COPYFILE_CLONE | COPYFILE_NOFOLLOW) == 0;  // shares the blocks on APFS
#else
  std::error_code ec;
  return fs::copy_file(from, to, ec) && !ec;
#endif
}

bool inside(const std::string& path, const std::string& dir) {
  return path == dir || (path.size() > dir.size() && path.compare(0, dir.size(), dir) == 0 && path[dir.size()] == '/');
}

}  // namespace

ProjectCopy::~ProjectCopy() {
  std::error_code ec;
  if (!temp_.empty()) fs::remove_all(temp_, ec);
}

bool ProjectCopy::create(const std::string& cwd, const std::atomic<bool>& cancel, std::string& error) {
  std::string out, ignored;
  if (!git({"rev-parse", "--show-toplevel"}, cwd, out, ignored, &cancel)) {
    error = "it needs a git repository: the agent works in a private copy made from one, and " + cwd + " isn't in any";
    return false;
  }
  while (!out.empty() && out.back() == '\n') out.pop_back();
  std::error_code ec;
  root_ = fs::canonical(out, ec).string();
  const std::string here = fs::canonical(cwd, ec).string();
  if (ec || !inside(here, root_)) { error = "can't find the repository " + cwd + " is in"; return false; }
  if (!git({"ls-files", "-z", "--cached", "--others", "--exclude-standard"}, root_, out, error, &cancel)) return false;
  const std::set<std::string> files = split_nul(out);
  if (files.size() > kMaxFiles) { error = "the repository has too many files to copy"; return false; }

  std::string temp = (fs::temp_directory_path(ec) / "pikachu-task-XXXXXX").string();
  if (ec || !mkdtemp(temp.data())) { error = "can't make a temporary folder"; return false; }
  temp_ = fs::canonical(temp, ec).string();
  if (ec) { temp_ = temp; error = "can't use the temporary folder"; return false; }
  copy_ = temp_ + "/" + fs::path(root_).filename().string();
  // Without checking out: that could run the user's filters, and the files are copied as they are anyway.
  if (!git({"clone", "--quiet", "--shared", "--no-checkout", "--template=", "--", root_, copy_}, temp_, out, error, &cancel))
    return false;
  if (!git({"remote", "remove", "origin"}, copy_, out, error, &cancel)) return false;  // nothing can be pushed to the project
  if (git({"rev-parse", "--verify", "--quiet", "HEAD"}, copy_, out, ignored, &cancel) &&
      !git({"read-tree", "HEAD"}, copy_, out, error, &cancel))
    return false;

  uintmax_t bytes = 0;
  for (const std::string& rel : files) {
    if (cancel.load()) { error = "cancelled"; return false; }
    const fs::path from = fs::path(root_) / rel, to = fs::path(copy_) / rel;
    const fs::file_status st = fs::symlink_status(from, ec);
    if (ec || (!fs::is_regular_file(st) && !fs::is_symlink(st))) continue;  // deleted, or a submodule
    fs::create_directories(to.parent_path(), ec);
    Entry e;
    if (fs::is_symlink(st)) {
      const std::string target = fs::read_symlink(from, ec).string();
      // A link to somewhere in the project must lead to the copy, or writing through it would change the project.
      fs::create_symlink(inside(target, root_) ? copy_ + target.substr(root_.size()) : target, to, ec);
    } else {
      bytes += fs::file_size(from, ec);
      if (bytes > kMaxBytes) { error = "the repository's files are too big to copy (over 4 GB)"; return false; }
      if (!clone_file(from, to) || !digest_file(to, e.digest)) { error = "can't copy " + rel; return false; }
      e.size = fs::file_size(to, ec);
      e.time = fs::last_write_time(to, ec);
    }
    entries_[rel] = std::move(e);
  }
  cwd_ = copy_ + here.substr(root_.size());
  fs::create_directories(cwd_, ec);
  return true;
}

// Whether the file at `now` is what was copied for `rel`; for one that wasn't there, that it still isn't.
bool ProjectCopy::same_as_copied(const std::string& rel, const fs::path& now) const {
  std::error_code ec;
  const fs::file_status st = fs::symlink_status(now, ec);
  const auto it = entries_.find(rel);
  if (it == entries_.end()) return !fs::exists(st);
  if (!fs::is_regular_file(st)) return it->second.digest.empty() && fs::is_symlink(st);
  std::string digest;
  return digest_file(now, digest) && digest == it->second.digest;
}

bool ProjectCopy::changes(const std::vector<std::string>& files, std::vector<Change>& in, std::vector<std::string>& outside,
                          std::string& error) const {
  std::string out;
  if (!git({"ls-files", "-z", "--cached", "--others", "--exclude-standard"}, copy_, out, error)) return false;
  std::set<std::string> all = split_nul(out);
  for (const auto& [rel, entry] : entries_) all.insert(rel);
  std::error_code ec;
  // A file the task names counts even if git ignores it.
  for (const std::string& f : files)
    if (f.size() > root_.size() && fs::is_regular_file(fs::symlink_status(copy_ + f.substr(root_.size()), ec)))
      all.insert(f.substr(root_.size() + 1));

  for (const std::string& rel : all) {
    const fs::path now = fs::path(copy_) / rel;
    const fs::file_status st = fs::symlink_status(now, ec);
    const auto entry = entries_.find(rel);
    const std::string path = root_ + "/" + rel;
    if (!std::any_of(files.begin(), files.end(), [&](const std::string& f) { return inside(path, f); })) {
      const bool changed = entry == entries_.end() ? fs::exists(st)
                           : entry->second.digest.empty() ? !fs::is_symlink(st)
                           : !fs::is_regular_file(st) || fs::file_size(now, ec) != entry->second.size ||
                                 fs::last_write_time(now, ec) != entry->second.time;
      if (changed) outside.push_back(rel);
      continue;
    }
    if (same_as_copied(rel, now)) continue;
    Change c;
    c.path = path;
    if (!fs::exists(st)) {
      c.deleted = true;
    } else if (!fs::is_regular_file(st) || fs::weakly_canonical(now, ec).string() != now.string()) {
      c.problem = "it isn't an ordinary file any more";
    } else {
      std::string why;
      if (!read_all(now, c.content, why)) c.problem = why;
      c.executable = (st.permissions() & fs::perms::owner_exec) != fs::perms::none;
    }
    in.push_back(std::move(c));
  }
  return true;
}

bool ProjectCopy::take_back(const Change& change, std::string& error) const {
  std::error_code ec;
  if (!change.problem.empty()) { error = change.problem; return false; }
  if (fs::weakly_canonical(change.path, ec).string() != change.path || ec) {
    error = "a link leads somewhere else";
    return false;
  }
  if (!same_as_copied(change.path.substr(root_.size() + 1), change.path)) {
    error = "it changed in the project meanwhile";
    return false;
  }
  if (change.deleted) {
    if (fs::remove(change.path, ec) && !ec) return true;
    error = "can't delete it";
    return false;
  }
  if (!write_all(change.path, change.content, error)) return false;
  if (change.executable)
    fs::permissions(change.path, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add, ec);
  return true;
}

}  // namespace ax
