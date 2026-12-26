#include "undo_internal.hpp"

#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>

#include <future>
#include <tuple>

#include "file_io.hpp"

namespace ax {
namespace fs = std::filesystem;
using namespace undo_detail;

namespace {

constexpr int kWriteAttempts = 3;  // of the index, as files may change while it's written

const std::string kNul(1, '\0');

// Folders whose contents are usually ignored, for a project without a repository to say so.
constexpr const char* kUsuallyIgnored[] = {"node_modules", ".venv",   "venv",   "__pycache__",
                                           ".tox",         ".gradle", ".cache", "DerivedData"};

// What git gave for one ls-files call.
struct Listing {
  std::vector<std::string> paths;
  bool ok = false, too_many = false;
  std::string error;
};

// The files of a folder, and what is ignored in it.
struct Listings {
  Listing files, ignored;
};

// What git printed for one command.
struct Output {
  bool ok = false;
  std::string text, error;
};

bool never_saved(std::string part) {
  if (part.empty() || part == "." || part == ".." || part == ".DS_Store") return true;
  for (char& c : part) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return part == ".git";
}

// Whether `path` stays inside the project and names nothing that is never saved.
bool saveable(std::string_view path) {
  for (;;) {
    const size_t end = path.find('/');
    if (never_saved(std::string(path.substr(0, end)))) return false;
    if (end == std::string_view::npos) return true;
    path.remove_prefix(end + 1);
  }
}

// Whether a file is kept as it is now: links, and files that can be read and aren't too large.
bool keepable(const std::string& full, const struct stat& st, int64_t limit) {
  if (S_ISLNK(st.st_mode)) return true;
  return S_ISREG(st.st_mode) && st.st_size <= limit && access(full.c_str(), R_OK) == 0;
}

// Lists the files `kinds` picks, and what is ignored, at the same time. run(args, ours) makes a Listing.
template <class Run>
Listings list_both(const Run& run, const std::vector<std::string>& args, const char* kinds, bool ours) {
  std::vector<std::string> files = args, ignored = args;
  files.push_back(kinds);
  ignored.insert(ignored.end(), {"-o", "-i", "--directory"});
  auto second = std::async(std::launch::async, run, ignored, ours);
  Listing first = std::async(std::launch::async, run, files, ours).get();
  return {std::move(first), second.get()};
}

std::set<std::string> folder_entries(const std::string& dir) {
  std::set<std::string> names;
  if (DIR* d = opendir(dir.c_str())) {
    while (const dirent* e = readdir(d)) names.insert(e->d_name);
    closedir(d);
  }
  return names;
}

std::string too_many_files() { return "there are more than " + std::to_string(kMaxFiles) + " files"; }

bool user_ref(std::string_view name) {
  return name.starts_with("refs/heads/") || name.starts_with("refs/tags/") || name == "refs/stash";
}

// The project's branches, tags and stash, from `git show-ref`.
std::string user_refs(std::string_view shown) {
  std::string out;
  while (!shown.empty()) {
    const size_t end = std::min(shown.find('\n'), shown.size());
    const std::string_view line = shown.substr(0, end);
    shown.remove_prefix(std::min(end + 1, shown.size()));
    const size_t space = line.find(' ');
    if (space != std::string_view::npos && user_ref(line.substr(space + 1))) out.append("r").append(line).append(kNul);
  }
  return out;
}

// What is saved alongside the files: see kMeta. A template since Scan is private to Undo.
template <class Scan>
std::string meta_record(const Scan& s) {
  std::string meta;
  for (const auto& [path, st] : s.files) {
    const uint32_t perm = st.mode & 07777, usual = st.mode & 0100 ? 0755u : 0644u;
    if (!S_ISREG(st.mode) || perm == usual) continue;
    char octal[16];
    std::snprintf(octal, sizeof octal, "m%o ", perm);
    meta += octal + path + kNul;
  }
  for (const std::string& path : s.left_out) meta += "u" + path + kNul;
  return meta + s.refs;
}

// The last save, from `git for-each-ref`: its commit and tree, "" if there is none.
std::pair<std::string, std::string> saved_tip(const std::string& shown) {
  const size_t space = shown.find(' ');
  const std::string commit = space == std::string::npos ? "" : shown.substr(0, space);
  return {commit, commit.empty() ? "" : one_line(shown.substr(space + 1), 100)};
}

// For `update-index --index-info`: the files in the index that are gone.
template <class Scan>
std::string removals(const Scan& s) {
  std::string out;
  for (const std::string& path : s.in_index)
    if (path != kMeta && !s.files.count(path)) out += "0 " + std::string(kNone) + "\t" + path + kNul;
  return out;
}

// The message of a save: what it is of, then trailers that list() reads back.
std::string save_message(const std::string& subject, const std::string& kind, const std::string& turn, const std::string& of,
                         size_t files, const std::string& prompt) {
  std::string out = one_line(subject, 200) + "\n";
  const auto trailer = [&](const char* name, const std::string& value) { out += std::string("\nAx-") + name + ": " + value; };
  trailer("Kind", kind);
  trailer("Turn", one_line(turn, 40));
  trailer("Of", one_line(of, 40));
  trailer("Files", std::to_string(files));
  trailer("Prompt", one_line(prompt, 200));
  return out + "\n";
}

}  // namespace

Undo::Stamp Undo::Stamp::of(const struct stat& st) {
  return {static_cast<uint32_t>(st.st_mode), static_cast<int64_t>(st.st_size), ns(st, false), ns(st, true),
          static_cast<uint64_t>(st.st_ino)};
}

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
  if (it == s.names.end()) it = s.names.emplace(dir, folder_entries(root_ + "/" + dir)).first;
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
  if (path == kMeta || s.files.count(path) || !saveable(path)) return;
  struct stat st {};
  const std::string full = root_ + "/" + path;
  if (!real_parents(path, s.folders) || lstat(full.c_str(), &st) != 0) return;
  if (S_ISDIR(st.st_mode)) {
    struct stat git {};
    if (lstat((full + "/.git").c_str(), &git) == 0) repos.push_back(path);
    return;
  }
  if (!keepable(full, st, ignored ? kMaxIgnoredFile : kMaxFile)) {
    s.left_out.insert(path);
    return;
  }
  // The same file under another name, such as one that differs only in case.
  if (st.st_nlink == 1 && !s.inodes.emplace(static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino)).second) return;
  s.bytes += st.st_size;
  s.files[path] = Stamp::of(st);
}

bool Undo::scan_repo(Scan& s, const std::string& prefix, int depth, std::string& error, const std::atomic<bool>* cancel) {
  const auto run = [&](std::vector<std::string> args, bool ours) {
    block_sigint();
    Listing out;
    Parts parts([&](std::string path) {
      if (out.paths.size() > 2 * kMaxFiles) out.too_many = true;
      else out.paths.push_back(std::move(path));
    });
    out.ok = git(args, "", [&](std::string_view text) { return parts.feed(text) && !out.too_many; }, out.error, cancel, ours);
    return out;
  };

  const bool top = prefix.empty();
  const std::string dir = top ? root_ : root_ + "/" + prefix;
  const std::string before = top ? "" : prefix + "/";
  Listings listed = list_both(run, {"-C", dir, "ls-files", "-z", "--exclude-standard"}, "-co", false);
  if (!listed.files.ok && !listed.files.too_many && !(cancel && cancel->load())) {
    if (!top) {  // a repository that git can't list
      s.left_out.insert(prefix);
      return true;
    }
    // Without a repository, use ax's, so .gitignore files still work. What is usually ignored has to be listed.
    std::vector<std::string> args = {"ls-files", "-z", "--exclude-standard"};
    for (const char* name : kUsuallyIgnored) args.insert(args.end(), {"-x", std::string(name) + "/"});
    listed = list_both(run, args, "-o", true);
  }
  for (const Listing* listing : {&listed.files, &listed.ignored}) {
    if (listing->ok && !listing->too_many) continue;
    error = listing->too_many ? too_many_files() : listing->error;
    return false;
  }

  std::vector<std::string> repos;
  const auto take = [&](const Listing& listing, bool is_ignored) {
    for (std::string path : listing.paths) {
      const bool folder = !path.empty() && path.back() == '/';
      if (folder) path.pop_back();
      if (folder && is_ignored) s.left_out.insert(before + path);
      else add(s, before + path, is_ignored, repos);
    }
  };
  take(listed.files, false);
  take(listed.ignored, true);
  if (s.files.size() > kMaxFiles) {
    error = too_many_files();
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
  const auto start = [&](std::vector<std::string> args, bool ours) {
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
  for (const Output* o : {&saved, &latest}) {
    if (o->ok) continue;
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
  if (s.bytes > kMaxTotal) {
    error = "there are more than 2 GB of files";
    return false;
  }
  if (s.files.size() > kMaxFiles) {
    error = too_many_files();
    return false;
  }
  s.refs += user_refs(refs);
  return true;
}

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
  const auto index_stamp = [&] {
    struct stat st {};
    return stat((dir_ + "/index").c_str(), &st) != 0 ? Stamp{} : Stamp::of(st);
  };
  std::string out, tip, tip_tree;

  // Brings the index up to date with what was scanned, and adds the record kept beside the files.
  const auto write_index = [&](const Scan& s, const std::string& meta, bool same_index) {
    std::string gone = removals(s), all;
    for (const auto& entry : s.files) all += entry.first + kNul;
    if (!same_index) {
      std::string blob;
      if (!git({"hash-object", "-w", "--no-filters", "--stdin"}, meta.empty() ? kNul : meta, blob, error, cancel)) return false;
      gone += "100644 " + one_line(blob, 100) + "\t" + kMeta + kNul;
    }
    const auto update = [&](const std::vector<std::string>& args, const std::string& input) {
      return input.empty() || git(args, input, out, error, cancel);
    };
    // Removed first, because a file may have become a folder.
    return update({"update-index", "-z", "--index-info"}, gone) &&
           update({"update-index", "--add", "--remove", "-z", "--stdin"}, all);
  };

  for (int attempt = 1;; ++attempt) {
    Scan s;
    if (!scan(s, error, cancel)) return false;
    std::string meta = meta_record(s);
    std::tie(tip, tip_tree) = saved_tip(s.tip);
    // Whether the index is as the last save left it.
    const bool same_index = !tip.empty() && tip == last_tip_ && meta == last_meta_ && index_stamp() == last_index_;
    if (same_index && s.files == last_.files) {
      last_ = std::move(s);
      return true;
    }
    if (!write_index(s, meta, same_index)) {
      if (attempt < kWriteAttempts && !(cancel && cancel->load())) continue;  // files may have changed in the meantime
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

  // Commits the tree, on top of the last save.
  size_t files = 0;
  std::vector<std::string> commit = {"commit-tree", tree, "-F", "-"};
  if (!tip.empty()) {
    Changes changes;
    if (!diff(tip, tree, changes, error)) return false;
    files = changes.size();
    if (changed)
      for (const auto& entry : changes) changed->insert(entry.first);
    commit.insert(commit.end(), {"-p", tip});
  }
  const std::string message = save_message(tip.empty() ? "the first save" : mark.what, kind, mark.turn, of, files, mark.prompt);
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

}  // namespace ax
