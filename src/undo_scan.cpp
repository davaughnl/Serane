#include "undo_internal.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <future>
#include <random>
#include <thread>
#include <tuple>

#include "term_ui.hpp"
#include "tools.hpp"
#include "file_io.hpp"


namespace ax {
namespace fs = std::filesystem;
using namespace undo_detail;

bool Undo::real_parents(const std::string& path, std::map<std::string, bool>& folders) const {
  for (size_t end = path.find('/'); end != std::string::npos; end = path.find('/', end + 1)) {
    const std::string dir = path.substr(0, end);
    auto it = folders.find(dir);
    if (it == folders.end()) {
      struct stat st {};
      it = folders.emplace(dir, lstat((root_ + "/" + dir).c_str(), &st) == 0 && S_ISDIR(st.st_mode)).first;
    }
    if (!it->second) return false;
  }
  return true;
}

std::string Undo::real_name(Scan& s, const std::string& dir, const std::string& name) const {
  if (!s.ignores_case) return name;
  auto it = s.names.find(dir);
  if (it == s.names.end()) {
    it = s.names.emplace(dir, std::set<std::string>()).first;
    if (DIR* d = opendir((root_ + "/" + dir).c_str())) {
      while (const dirent* e = readdir(d)) it->second.insert(e->d_name);
      closedir(d);
    }
  }
  if (it->second.count(name)) return name;
  struct stat st {}, other {};
  const std::string in = root_ + "/" + (dir.empty() ? "" : dir + "/");
  if (lstat((in + name).c_str(), &st) != 0) return name;
  // Only one that differs in case: another name for the same file could also be a hard link.
  for (const std::string& n : it->second)
    if (strcasecmp(n.c_str(), name.c_str()) == 0 && lstat((in + n).c_str(), &other) == 0 && other.st_ino == st.st_ino &&
        other.st_dev == st.st_dev)
      return n;
  return name;
}

// `path` as it is written on disk. git goes on listing a file by its old name if only its case has changed.
std::string Undo::real_path(Scan& s, const std::string& path) const {
  if (!s.ignores_case) return path;
  const size_t slash = path.rfind('/');
  if (slash == std::string::npos) return real_name(s, "", path);
  const std::string dir = path.substr(0, slash);
  auto it = s.real_dirs.find(dir);
  if (it == s.real_dirs.end()) it = s.real_dirs.emplace(dir, real_path(s, dir)).first;
  const std::string real = it->second;
  return real + "/" + real_name(s, real, path.substr(slash + 1));
}

void Undo::add(Scan& s, const std::string& listed, bool ignored, std::vector<std::string>& repos) const {
  if (listed.empty() || listed == kMeta || !real_parents(listed, s.folders)) return;
  const std::string path = real_path(s, listed);
  if (path == kMeta || s.files.count(path)) return;
  for (size_t from = 0; from != std::string::npos;) {
    const size_t end = path.find('/', from);
    std::string part = path.substr(from, end == std::string::npos ? end : end - from);
    if (part.empty() || part == "." || part == ".." || part == ".DS_Store") return;
    for (char& c : part) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (part == ".git") return;
    from = end == std::string::npos ? end : end + 1;
  }
  struct stat st {};
  const std::string full = root_ + "/" + path;
  if (!real_parents(path, s.folders) || lstat(full.c_str(), &st) != 0) return;
  if (S_ISDIR(st.st_mode)) {
    struct stat git {};
    if (lstat((full + "/.git").c_str(), &git) == 0) repos.push_back(path);
    return;
  }
  const bool regular = S_ISREG(st.st_mode);
  if ((!regular && !S_ISLNK(st.st_mode)) ||
      (regular && (st.st_size > (ignored ? kMaxIgnoredFile : kMaxFile) || access(full.c_str(), R_OK) != 0))) {
    s.left_out.insert(path);
    return;
  }
  // The same file under another name, such as one that differs only in case.
  if (st.st_nlink == 1 && !s.inodes.emplace(static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino)).second) return;
  s.bytes += st.st_size;
  s.files[path] = Stamp{static_cast<uint32_t>(st.st_mode), static_cast<int64_t>(st.st_size), ns(st, false), ns(st, true),
                        static_cast<uint64_t>(st.st_ino)};
}

bool Undo::scan_repo(Scan& s, const std::string& prefix, int depth, std::string& error, const std::atomic<bool>* cancel) {
  struct Listing {
    std::vector<std::string> paths;
    bool ok = false, too_many = false;
    std::string error;
  };
  auto run = [&](std::vector<std::string> args, bool ours) {
    block_sigint();
    Listing l;
    Parts parts([&](std::string path) {
      if (l.paths.size() > 2 * kMaxFiles) l.too_many = true;
      else l.paths.push_back(std::move(path));
    });
    l.ok = git(args, "", [&](std::string_view text) { return parts.feed(text) && !l.too_many; }, l.error, cancel, ours);
    return l;
  };
  auto list = [&](const std::vector<std::string>& args, const char* kinds, bool ours) {
    std::vector<std::string> files = args, ignored = args;
    files.push_back(kinds);
    ignored.insert(ignored.end(), {"-o", "-i", "--directory"});
    auto other = std::async(std::launch::async, run, ignored, ours);
    Listing first = std::async(std::launch::async, run, files, ours).get();
    return std::make_pair(std::move(first), other.get());
  };
  const std::string dir = prefix.empty() ? root_ : root_ + "/" + prefix;
  const std::string before = prefix.empty() ? "" : prefix + "/";
  auto [files, ignored] = list({"-C", dir, "ls-files", "-z", "--exclude-standard"}, "-co", false);
  if (!files.ok && !files.too_many && !(cancel && cancel->load())) {
    if (!prefix.empty()) {  // a repository that git can't list
      s.left_out.insert(prefix);
      return true;
    }
    // Without a repository, use ax's, so .gitignore files still work. What is usually ignored has to be listed.
    std::vector<std::string> args = {"ls-files", "-z", "--exclude-standard"};
    for (const char* name : {"node_modules", ".venv", "venv", "__pycache__", ".tox", ".gradle", ".cache", "DerivedData"}) {
      args.push_back("-x");
      args.push_back(std::string(name) + "/");
    }
    std::tie(files, ignored) = list(args, "-o", true);
  }
  for (const Listing* l : {&files, &ignored}) {
    if (l->too_many) error = "there are more than " + std::to_string(kMaxFiles) + " files";
    else if (!l->ok) error = l->error;
    if (l->too_many || !l->ok) return false;
  }

  std::vector<std::string> repos;
  for (const Listing* l : {&files, &ignored})
    for (std::string path : l->paths) {
      const bool folder = !path.empty() && path.back() == '/';
      if (folder) path.pop_back();
      if (folder && l == &ignored) s.left_out.insert(before + path);
      else add(s, before + path, l == &ignored, repos);
    }
  if (s.files.size() > kMaxFiles) {
    error = "there are more than " + std::to_string(kMaxFiles) + " files";
    return false;
  }
  for (const std::string& repo : repos) {
    if (depth >= kMaxDepth) s.left_out.insert(repo);
    else if (!scan_repo(s, repo, depth + 1, error, cancel)) return false;
  }
  return true;
}

bool Undo::scan(Scan& s, std::string& error, const std::atomic<bool>* cancel) {
  s = {};
#if defined(__APPLE__)
  s.ignores_case = pathconf(root_.c_str(), _PC_CASE_SENSITIVE) == 0;
#endif
  // All of this only reads, so do it at the same time.
  struct Output {
    bool ok = false;
    std::string text, error;
  };
  auto start = [&](std::vector<std::string> args, bool ours) {
    return std::async(std::launch::async, [this, cancel, ours, args = std::move(args)] {
      block_sigint();
      Output o;
      o.ok = git(args, "", o.text, o.error, cancel, ours);
      return o;
    });
  };
  auto index = start({"ls-files", "-z"}, true);
  auto tip = start({"for-each-ref", "--format=%(objectname) %(tree)", kRef}, true);
  auto show_ref = start({"show-ref"}, false);  // fails if there are none
  const bool scanned = scan_repo(s, "", 0, error, cancel);
  const Output saved = index.get(), latest = tip.get();
  const std::string refs = show_ref.get().text;
  if (!scanned) return false;
  for (const Output* o : {&saved, &latest})
    if (!o->ok) {
      error = o->error;
      return false;
    }
  s.tip = latest.text;

  // Once saved, a file stays saved, even if it is ignored later.
  Parts([&](std::string path) { s.in_index.insert(std::move(path)); }).feed(saved.text);
  std::vector<std::string> repos;
  for (const std::string& path : s.in_index) add(s, path, false, repos);
  s.names.clear();  // only needed for this
  s.real_dirs.clear();
  if (s.files.size() > kMaxFiles || s.bytes > kMaxTotal) {
    error = s.bytes > kMaxTotal ? "there are more than 2 GB of files" : "there are more than " + std::to_string(kMaxFiles) + " files";
    return false;
  }
  for (size_t pos = 0; pos < refs.size();) {
    const size_t end = std::min(refs.find('\n', pos), refs.size());
    const std::string line = refs.substr(pos, end - pos);
    const size_t space = line.find(' ');
    const std::string name = space == std::string::npos ? "" : line.substr(space + 1);
    if (name.rfind("refs/heads/", 0) == 0 || name.rfind("refs/tags/", 0) == 0 || name == "refs/stash")
      s.refs += "r" + line + std::string(1, '\0');
    pos = end + 1;
  }
  return true;
}

// --- Saving

bool Undo::save(const Mark& mark, std::string& error, const std::atomic<bool>* cancel, std::set<std::string>* changed) {
  const auto held = lock(error, cancel);
  if (!held) return false;
  struct statvfs disk {};
  if (statvfs(dir_.c_str(), &disk) == 0 && static_cast<double>(disk.f_bavail) * static_cast<double>(disk.f_frsize) < kMinFree) {
    error = "less than 1 GB of disk space is left";
    return false;
  }
  return save_locked(mark, mark.turn.empty() ? "outside" : "step", "", error, cancel, changed);
}

bool Undo::save_locked(const Mark& mark, const std::string& kind, const std::string& of, std::string& error,
                       const std::atomic<bool>* cancel, std::set<std::string>* changed) {
  auto index_stamp = [&] {
    struct stat st {};
    if (stat((dir_ + "/index").c_str(), &st) != 0) return Stamp{};
    return Stamp{static_cast<uint32_t>(st.st_mode), static_cast<int64_t>(st.st_size), ns(st, false), ns(st, true),
                 static_cast<uint64_t>(st.st_ino)};
  };
  std::string out, tip, tip_tree;
  for (int attempt = 0;; ++attempt) {
    Scan s;
    if (!scan(s, error, cancel)) return false;
    std::string meta;
    const std::string end(1, '\0');
    for (const auto& [path, st] : s.files) {
      const uint32_t perm = st.mode & 07777;
      char octal[16];
      std::snprintf(octal, sizeof octal, "m%o ", perm);
      if (S_ISREG(st.mode) && perm != (st.mode & 0100 ? 0755u : 0644u)) meta += octal + path + end;
    }
    for (const std::string& path : s.left_out) meta += "u" + path + end;
    meta += s.refs;

    const size_t space = s.tip.find(' ');
    tip = space == std::string::npos ? "" : s.tip.substr(0, space);
    tip_tree = tip.empty() ? "" : one_line(s.tip.substr(space + 1), 100);
    // Whether the index is as the last save left it.
    const bool same_index = !tip.empty() && tip == last_tip_ && meta == last_meta_ && index_stamp() == last_index_;
    if (same_index && s.files == last_.files) {
      last_ = std::move(s);
      return true;
    }

    std::string gone, all;
    for (const std::string& path : s.in_index)
      if (path != kMeta && !s.files.count(path)) gone += "0 " + std::string(kNone) + "\t" + path + end;
    for (const auto& [path, st] : s.files) all += path + end;
    std::string blob;
    if (!same_index && !git({"hash-object", "-w", "--no-filters", "--stdin"}, meta.empty() ? end : meta, blob, error, cancel)) return false;
    if (!same_index) gone += "100644 " + one_line(blob, 100) + "\t" + kMeta + end;
    // Removed first, because a file may have become a folder.
    if ((!gone.empty() && !git({"update-index", "-z", "--index-info"}, gone, out, error, cancel)) ||
        (!all.empty() && !git({"update-index", "--add", "--remove", "-z", "--stdin"}, all, out, error, cancel))) {
      if (attempt < 2 && !(cancel && cancel->load())) continue;  // files may have changed in the meantime
      return false;
    }
    last_tip_.clear();  // until this is saved, the index isn't
    if (!git({"write-tree"}, "", out, error, cancel)) return false;
    last_ = std::move(s);
    last_meta_ = std::move(meta);
    break;
  }
  const std::string tree = one_line(out, 100);
  last_index_ = index_stamp();
  if (tree == tip_tree) {
    last_tip_ = tip;
    return true;
  }

  size_t files = 0;
  if (!tip.empty()) {
    Changes changes;
    if (!diff(tip, tree, changes, error)) return false;
    files = changes.size();
    if (changed)
      for (const auto& entry : changes) changed->insert(entry.first);
  }
  const std::string message = one_line(tip.empty() ? "the first save" : mark.what, 200) + "\n\nAx-Kind: " + kind + "\nAx-Turn: " +
                              one_line(mark.turn, 40) + "\nAx-Of: " + one_line(of, 40) + "\nAx-Files: " + std::to_string(files) +
                              "\nAx-Prompt: " + one_line(mark.prompt, 200) + "\n";
  std::vector<std::string> commit = {"commit-tree", tree, "-F", "-"};
  if (!tip.empty()) commit.insert(commit.end(), {"-p", tip});
  if (!git(commit, message, out, error)) return false;
  const std::string id = one_line(out, 100);
  if (!git({"update-ref", kRef, id, tip.empty() ? kNone : tip}, "", out, error)) return false;
  last_tip_ = id;
  if (kind == "step" && files > 0) {  // see elsewhere(). Without it, this can still be undone from the project's root
    const std::string path = dir_ + "/from-" + hash_text(cwd_);
    std::string ignored;
    if (write_all(path, cwd_, ignored)) utimes(path.c_str(), nullptr);
  }
  return true;
}

// --- Reading what was saved


}  // namespace ax
