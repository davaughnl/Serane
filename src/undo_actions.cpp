#include "undo_internal.hpp"

#include <sys/stat.h>

#include <optional>
#include <sstream>

#include "file_io.hpp"
#include "term_ui.hpp"

namespace ax {
namespace fs = std::filesystem;
using namespace undo_detail;

namespace {

// --- Reading what git prints

// A sink for a child's output that hands each NUL-ended part to `parts`.
auto into(Parts& parts) {
  return [&parts](std::string_view text) { return parts.feed(text); };
}

// One record of the log: id, parents, time and subject on a line each, then the trailers.
Undo::Point parse_point(const std::string& record) {
  Undo::Point p;
  std::istringstream lines(record);
  std::string parents, when, line;
  std::getline(lines, p.id);
  std::getline(lines, parents);
  std::getline(lines, when);
  std::getline(lines, p.what);
  p.parent = parents.substr(0, parents.find(' '));
  p.when = static_cast<std::time_t>(std::atoll(when.c_str()));
  const std::pair<std::string_view, std::string*> trailers[] = {
      {"Ax-Kind: ", &p.kind}, {"Ax-Turn: ", &p.turn}, {"Ax-Of: ", &p.of}, {"Ax-Prompt: ", &p.prompt}};
  constexpr std::string_view kFiles = "Ax-Files: ";
  while (std::getline(lines, line)) {
    for (const auto& [key, to] : trailers)
      if (line.starts_with(key)) *to = line.substr(key.size());
    if (line.starts_with(kFiles) && line.size() > kFiles.size())
      p.files = static_cast<size_t>(std::atoll(line.c_str() + kFiles.size()));
  }
  return p;
}

// Follows the output of `git cat-file --batch`: for each id asked, "<id> blob <size>\n", the content and "\n".
class BlobStream {
 public:
  BlobStream(std::vector<std::string> ids, std::function<void(size_t, const std::string&)> use)
      : ids_(std::move(ids)), use_(std::move(use)) {}

  // False if the output isn't about the blob that was asked for next.
  bool feed(std::string_view text) {
    buffer_.append(text);
    for (;;) {
      if (!size_) {
        const size_t end = buffer_.find('\n');
        if (end == std::string::npos) return true;
        const std::string header = buffer_.substr(0, end);
        buffer_.erase(0, end + 1);
        if (read_ >= ids_.size() || !header.starts_with(ids_[read_] + " blob ")) return false;
        size_ = static_cast<size_t>(std::strtoull(header.c_str() + header.rfind(' ') + 1, nullptr, 10));
      }
      if (buffer_.size() < *size_ + 1) return true;
      const std::string content = buffer_.substr(0, *size_);
      buffer_.erase(0, *size_ + 1);
      size_.reset();
      use_(read_++, content);
    }
  }
  size_t read() const { return read_; }

 private:
  std::vector<std::string> ids_;
  std::function<void(size_t, const std::string&)> use_;
  std::string buffer_;
  std::optional<size_t> size_;  // of the blob whose content is being read
  size_t read_ = 0;
};

// --- Writing files. Each of these returns why it failed, or "".

std::string last_error() { return std::strerror(errno); }

// Writes into the file that is there, which keeps its owner, ACL and extended attributes.
std::string overwrite(const std::string& full, mode_t now, mode_t perm, const std::string& content) {
  if (!(now & 0200) && chmod(full.c_str(), (now & 07777) | 0200) != 0) return last_error();
  std::string error;
  const bool ok = write_all(full, content, error);
  chmod(full.c_str(), ok ? perm : now & 07777);
  return ok ? "" : error;
}

bool write_fd(int fd, const std::string& content) {
  for (size_t done = 0; done < content.size();) {
    const ssize_t n = write(fd, content.data() + done, content.size() - done);
    if (n > 0) done += static_cast<size_t>(n);
    else if (n == 0 || errno != EINTR) return false;
  }
  return true;
}

std::string create_file(const std::string& path, mode_t perm, const std::string& content) {
  // Only this user can read it until it has its own permissions.
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return last_error();
  const bool ok = write_fd(fd, content) && fchmod(fd, perm) == 0 && (fsync(fd) == 0 || errno == EINVAL || errno == ENOTSUP);
  const int why = errno;
  close(fd);
  if (ok) return "";
  unlink(path.c_str());
  return std::strerror(why);
}

// Moves the new file `tmp` to `full`, or deletes it. If nothing was there, something that has appeared
// since isn't replaced.
std::string move_into_place(const std::string& tmp, const std::string& full, bool replacing) {
  if (!replacing && link(tmp.c_str(), full.c_str()) == 0) {
    unlink(tmp.c_str());
    return "";
  }
  // A disk without hard links falls back to rename.
  if ((replacing || errno != EEXIST) && rename(tmp.c_str(), full.c_str()) == 0) return "";
  const int why = errno;
  unlink(tmp.c_str());
  return why == EEXIST ? "something has just been put there" : std::strerror(why);
}

// Removes the folders above `path` that are empty now, except `keep`; rmdir leaves any others.
void remove_empty_folders(const std::string& root, const std::string& path, const std::string& keep) {
  for (size_t end = path.rfind('/'); end != std::string::npos && end > 0; end = path.rfind('/', end - 1)) {
    const std::string dir = root + "/" + path.substr(0, end);
    if (dir == keep || rmdir(dir.c_str()) != 0) return;
  }
}

// --- Choosing saves. The lists here are the oldest first.

bool is_step(const Undo::Point& p) { return p.kind == "step"; }

// The turns that changed files and haven't been undone, the latest last.
std::vector<std::string> turns_to_undo(const std::vector<Undo::Point>& points) {
  std::vector<std::string> turns;
  for (const Undo::Point& p : points) {
    if (p.parent.empty()) continue;  // what it changed isn't known
    const std::string& turn = is_step(p) ? p.turn : p.of;
    if (p.kind == "undo") {
      std::erase(turns, turn);
      continue;
    }
    const bool adds = (is_step(p) && p.files > 0) || p.kind == "redo";
    if (adds && std::find(turns.begin(), turns.end(), turn) == turns.end()) turns.push_back(turn);
  }
  return turns;
}

std::vector<Undo::Point> steps_of(const std::vector<Undo::Point>& points, const std::string& turn) {
  std::vector<Undo::Point> steps;
  for (const Undo::Point& p : points)
    if (is_step(p) && p.turn == turn && !p.parent.empty()) steps.push_back(p);
  return steps;
}

// The undos that can still be taken back, the latest last.
std::vector<Undo::Point> open_undos(const std::vector<Undo::Point>& points) {
  std::vector<Undo::Point> undos;
  for (const Undo::Point& p : points) {
    if (p.parent.empty()) continue;
    if (p.kind == "undo") undos.push_back(p);
    if (is_step(p) && p.files > 0) undos.clear();
    if (p.kind == "redo") std::erase_if(undos, [&](const Undo::Point& u) { return u.of == p.of; });
  }
  return undos;
}

// The one save whose id starts with `id`.
const Undo::Point* find_save(const std::vector<Undo::Point>& points, const std::string& id, std::string& error) {
  const Undo::Point* found = nullptr;
  for (const Undo::Point& p : points) {
    if (id.size() < 4 || !p.id.starts_with(id)) continue;
    if (found) {
      error = id + " could be more than one save; use more of its id";
      return nullptr;
    }
    found = &p;
  }
  if (!found) error = "there is no save " + id;
  return found;
}

std::string ref_name(const std::string& ref) {
  if (ref.starts_with("refs/heads/")) return "branch " + ref.substr(11);
  if (ref.starts_with("refs/tags/")) return "tag " + ref.substr(10);
  return "the latest stash";
}

// Says which of the refs there were are gone or elsewhere now.
void report_moved_refs(const std::map<std::string, std::string>& before, const std::map<std::string, std::string>& now,
                       std::vector<std::string>& out) {
  for (const auto& [ref, id] : before) {
    const auto it = now.find(ref);
    if (it != now.end() && it->second == id) continue;
    const std::string then = ref_name(ref) + " was at " + id.substr(0, 12);
    out.push_back(then + (it == now.end() ? ", and is gone" : ", and is now at " + it->second.substr(0, 12)));
  }
}

}  // namespace

bool Undo::list(std::vector<Point>& out, std::string& error) {
  out.clear();
  if (!open(error)) return false;
  if (is_first()) return true;
  const auto held = lock(error);
  return held && list_locked(out, error);
}

bool Undo::list_locked(std::vector<Point>& out, std::string& error) const {
  out.clear();
  std::string text;
  if (!git({"for-each-ref", kRef}, "", text, error)) return false;
  if (text.empty()) return true;
  Parts parts([&](std::string record) {
    Point p = parse_point(record);
    if (!p.id.empty()) out.push_back(std::move(p));
  });
  return git({"log", "-z", "--format=%H%n%P%n%ct%n%B", kRef}, "", into(parts), error) &&
         parts.feed(std::string_view("\0", 1));
}

bool Undo::read_meta(const std::string& commit, Meta& meta, std::string& error) const {
  meta = {};
  Parts parts([&](std::string record) {
    if (record.empty()) return;
    const char kind = record[0];
    if (kind == 'u') meta.left_out.insert(record.substr(1));
    const size_t space = record.find(' ');
    if (space == std::string::npos) return;
    const std::string value = record.substr(space + 1);
    if (kind == 'm') meta.perms[value] = static_cast<uint32_t>(std::strtoul(record.c_str() + 1, nullptr, 8));
    if (kind == 'r') meta.refs[value] = record.substr(1, space - 1);
  });
  return git({"cat-file", "blob", commit + ":" + kMeta}, "", into(parts), error);
}

bool Undo::diff(const std::string& from, const std::string& to, Changes& out, std::string& error) const {
  out.clear();
  Meta before, after;
  if (!read_meta(from, before, error) || !read_meta(to, after, error)) return false;

  // Two parts for each: ":<mode> <mode> <blob> <blob> <status>" and the path.
  std::string header;
  const auto side = [&header](size_t mode_at, size_t blob_at) {
    File f{header.substr(mode_at, 6), header.substr(blob_at, 40), 0};
    return f.mode == "000000" ? File{} : f;
  };
  Parts changed([&](std::string part) {
    if (header.empty()) {
      header = std::move(part);
      return;
    }
    if (part != kMeta) out[part] = Change{side(1, 15), side(8, 56)};
    header.clear();
  });
  if (!git({"diff-tree", "-r", "-z", "--raw", "--no-abbrev", "--no-renames", from, to}, "", into(changed), error))
    return false;

  // Files whose permissions alone changed.
  std::set<std::string> repermed;
  const auto differs = [&](const std::string& path) {
    const auto a = before.perms.find(path), b = after.perms.find(path);
    return a == before.perms.end() || b == after.perms.end() || a->second != b->second;
  };
  for (const Meta* meta : {&before, &after})
    for (const auto& [path, perm] : meta->perms)
      if (!out.count(path) && differs(path)) repermed.insert(path);
  if (!repermed.empty()) {
    Parts tree([&](std::string entry) {  // "<mode> blob <id>\t<path>"
      const size_t tab = entry.find('\t');
      if (tab == std::string::npos || tab < 52) return;
      const std::string path = entry.substr(tab + 1);
      if (!repermed.count(path)) return;
      const File f{entry.substr(0, 6), entry.substr(12, 40), 0};
      out[path] = {f, f};
    });
    if (!git({"ls-tree", "-r", "-z", to}, "", into(tree), error)) return false;
  }

  const auto set_perm = [](const Meta& meta, const std::string& path, File& f) {
    const auto it = meta.perms.find(path);
    f.perm = f.mode.empty() || it == meta.perms.end() ? default_perm(f.mode) : it->second;
  };
  for (auto& [path, c] : out) {
    set_perm(before, path, c.before);
    set_perm(after, path, c.after);
    if (c.before.mode.empty()) c.known_missing = !covers(before.left_out, path);
  }
  return true;
}

// --- Putting files back

std::string Undo::unchanged(const std::string& path, struct stat& st, bool& exists) const {
  exists = lstat((root_ + "/" + path).c_str(), &st) == 0;
  if (!exists) return errno == ENOENT || errno == ENOTDIR ? "" : std::strerror(errno);
  if (S_ISDIR(st.st_mode)) return "there is a folder there";
  const auto it = last_.files.find(path);
  if (it == last_.files.end()) return "what is there now isn't saved";
  return Stamp::of(st) == it->second ? "" : "it has just changed";
}

std::string Undo::remove_file(const std::string& path) {
  struct stat st {};
  bool exists = false;
  std::map<std::string, bool> folders;
  if (!real_parents(path, folders)) return "its folder has changed";
  if (std::string why = unchanged(path, st, exists); !why.empty()) return why;
  if (!exists) return "";
  if (unlink((root_ + "/" + path).c_str()) != 0) return last_error();
  remove_empty_folders(root_, path, cwd_);
  return "";
}

std::string Undo::write_file(const std::string& path, const File& f, const std::string& content) {
  const std::string full = root_ + "/" + path;
  for (size_t end = path.find('/'); end != std::string::npos; end = path.find('/', end + 1)) {
    const std::string dir = root_ + "/" + path.substr(0, end);
    struct stat st {};
    if (lstat(dir.c_str(), &st) == 0 ? !S_ISDIR(st.st_mode) : mkdir(dir.c_str(), 0777) != 0)
      return path.substr(0, end) + " is in the way";
    // If only its case is different, it couldn't be removed because something else is in it.
    Scan s;
    s.ignores_case = last_.ignores_case;
    const fs::path wanted = path.substr(0, end);
    const std::string now = real_name(s, wanted.parent_path().string(), wanted.filename().string());
    if (now != wanted.filename()) rename((fs::path(dir).parent_path() / now).c_str(), dir.c_str());
  }
  struct stat st {};
  bool exists = false;
  if (std::string why = unchanged(path, st, exists); !why.empty()) return why;

  const mode_t perm = static_cast<mode_t>(f.perm);
  const bool link = is_link(f.mode);
  if (exists && S_ISREG(st.st_mode) && !link) return overwrite(full, st.st_mode, perm, content);
  const std::string tmp = full.substr(0, full.rfind('/')) + "/.serane-tmp-" + new_turn();
  if (link) {
    if (symlink(content.c_str(), tmp.c_str()) != 0) return last_error();
  } else if (std::string why = create_file(tmp, perm, content); !why.empty()) {
    return why;
  }
  return move_into_place(tmp, full, exists);
}

// The current files must have just been saved. `current` has an entry for each wanted file that exists.
void Undo::apply(const std::map<std::string, File>& wanted, const std::map<std::string, File>& current, Result& result) {
  const auto done = [&](const std::string& path, const std::string& why) {
    if (why.empty()) result.changed.push_back(path);
    else result.kept.push_back(path + ": " + why);
  };
  // For a file that already has the wanted content.
  const auto set_permissions = [&](const std::string& path, const File& f) -> std::string {
    std::map<std::string, bool> folders;
    if (!real_parents(path, folders)) return "its folder has changed";
    struct stat st {};
    bool exists = false;
    std::string why = unchanged(path, st, exists);
    if (why.empty() && (!exists || chmod((root_ + "/" + path).c_str(), static_cast<mode_t>(f.perm)) != 0)) why = last_error();
    return why;
  };
  const auto only_permissions_differ = [&](const std::string& path, const File& f) {
    const auto now = current.find(path);
    return now != current.end() && now->second.blob == f.blob && !is_link(f.mode) && !is_link(now->second.mode);
  };

  std::vector<std::pair<std::string, File>> writes;
  std::vector<std::string> ids;
  std::string request;
  // Removed first, because a folder may have to become a file. Deepest first.
  for (auto it = wanted.rbegin(); it != wanted.rend(); ++it) {
    const auto& [path, f] = *it;
    if (f.mode.empty()) done(path, remove_file(path));
    else if (only_permissions_differ(path, f)) done(path, set_permissions(path, f));
    else {
      writes.push_back(*it);
      ids.push_back(f.blob);
      request += f.blob + "\n";
    }
  }
  if (writes.empty()) return;

  BlobStream blobs(std::move(ids), [&](size_t i, const std::string& content) {
    done(writes[i].first, write_file(writes[i].first, writes[i].second, content));
  });
  std::string error;
  const bool ok = git({"cat-file", "--batch"}, request, [&](std::string_view text) { return blobs.feed(text); }, error);
  for (size_t i = blobs.read(); i < writes.size(); ++i)
    done(writes[i].first, "its saved copy can't be read" + (ok ? "" : " (" + error + ")"));
}

bool Undo::revert(const std::vector<Point>& points, Result& result, std::string& error) {
  Changes all;
  for (const Point& p : points) {
    if (p.parent.empty()) continue;
    Changes step;
    if (!diff(p.parent, p.id, step, error)) return false;
    for (auto& [path, c] : step) {
      auto [it, added] = all.emplace(path, c);
      if (added) continue;
      if (it->second.after != c.before) it->second.mixed = true;
      it->second.after = c.after;
    }
  }
  // The files that have changed since, against the save that was just made.
  Changes since;
  Meta before, now;
  if (points.empty() || points[0].parent.empty() || !diff(points.back().id, last_tip_, since, error) ||
      !read_meta(points[0].parent, before, error) || !read_meta(last_tip_, now, error))
    return false;
  std::map<std::string, File> wanted, current;
  for (const auto& [path, c] : all) {
    const auto later = since.find(path);
    const File file = later == since.end() ? c.after : later->second.after;
    if (file == c.before) continue;
    if (c.mixed || file != c.after) {
      result.kept.push_back(path + ": it has also been changed by something else");
    } else if (c.before.mode.empty() && !c.known_missing) {
      result.kept.push_back(path + ": it may have existed before, but wasn't saved");
    } else {
      wanted[path] = c.before;
      if (!file.mode.empty()) current[path] = file;
    }
  }
  apply(wanted, current, result);

  report_moved_refs(before.refs, now.refs, result.refs);
  return true;
}

bool Undo::undo(Result& result, std::string& error) {
  const auto held = lock(error);
  std::vector<Point> points;
  if (!held || !save_locked({"", "", "changes serane didn't make"}, "outside", "", error, nullptr, nullptr) || !list_locked(points, error))
    return false;
  std::reverse(points.begin(), points.end());
  std::vector<std::string> turns = turns_to_undo(points);
  if (turns.empty()) {
    error = "there is nothing to undo";
    return false;
  }
  // Skip any whose changes are already gone.
  for (;; turns.pop_back()) {
    const std::vector<Point> steps = steps_of(points, turns.back());
    result = {};
    if (!steps.empty()) {
      result.what = steps[0].prompt;
      if (!revert(steps, result, error)) return false;
    }
    if (!result.changed.empty() || !result.kept.empty()) break;
    if (turns.size() == 1) {
      error = "there is nothing left to undo";
      return false;
    }
  }
  return save_locked({"", result.what, "undo"}, "undo", turns.back(), error, nullptr, nullptr);
}

bool Undo::redo(Result& result, std::string& error) {
  const auto held = lock(error);
  std::vector<Point> points;
  if (!held || !save_locked({"", "", "changes serane didn't make"}, "outside", "", error, nullptr, nullptr) || !list_locked(points, error))
    return false;
  std::reverse(points.begin(), points.end());
  const std::vector<Point> undos = open_undos(points);
  if (undos.empty()) {
    error = "there is nothing to redo";
    return false;
  }
  const Point& last = undos.back();
  result.what = last.prompt;
  if (!revert({last}, result, error)) return false;
  result.refs.clear();
  return save_locked({"", result.what, "redo"}, "redo", last.of, error, nullptr, nullptr);
}

bool Undo::restore(const std::string& id, bool preview, Result& result, std::string& error) {
  const auto held = lock(error);
  std::vector<Point> points;
  if (!held || !save_locked({"", "", "changes serane didn't make"}, "outside", "", error, nullptr, nullptr) || !list_locked(points, error))
    return false;
  const Point* target = find_save(points, id, error);
  if (!target) return false;
  result.what = target->id.substr(0, 8);
  Changes changes;
  if (!diff(target->id, last_tip_, changes, error)) return false;
  std::map<std::string, File> wanted, current;
  for (const auto& [path, c] : changes) {
    if (c.before.mode.empty() && !c.known_missing) {
      result.kept.push_back(path + ": it may have existed then, but wasn't saved");
      continue;
    }
    if (preview) result.changed.push_back(path);
    wanted[path] = c.before;
    if (!c.after.mode.empty()) current[path] = c.after;
  }
  if (preview) return true;
  apply(wanted, current, result);
  return save_locked({new_turn(), "restore " + result.what, "restore " + result.what}, "step", "", error, nullptr, nullptr);
}

// --- The commands

namespace {

constexpr size_t kShownFiles = 20;
constexpr size_t kShownPoints = 30;

void print_some(Term& term, const char* style, const std::vector<std::string>& lines) {
  for (size_t i = 0; i < std::min(lines.size(), kShownFiles); ++i) term.styled(style, "  " + lines[i] + "\n");
  if (lines.size() > kShownFiles) term.styled(style, "  and " + std::to_string(lines.size() - kShownFiles) + " more\n");
}

std::string files_text(size_t n) { return std::to_string(n) + (n == 1 ? " file" : " files"); }

void print_point(Term& term, const Undo::Point& p) {
  char when[32];
  std::strftime(when, sizeof when, "%Y-%m-%d %H:%M", std::localtime(&p.when));
  term.styled(ansi::bold, p.id.substr(0, 8));
  term.styled(ansi::dim, std::string("  ") + when + "  ");
  term.out("after " + p.what);
  if (!p.prompt.empty() && p.prompt != p.what) term.styled(ansi::dim, "  (" + clip_text(p.prompt, 60) + ")");
  if (p.files > 0) term.styled(ansi::dim, "  " + files_text(p.files));
  term.out("\n");
}

void print_usage(Term& term, Undo& undo) {
  const Undo::Limits limits = Undo::limits();
  const Undo::Usage usage = undo.usage();
  char days[32];
  std::snprintf(days, sizeof days, "%g", static_cast<double>(limits.seconds) / static_cast<double>(kDay));
  term.styled(ansi::dim, "saves use " + size_text(usage.project) + " of " + size_text(limits.project) + " for this project, and " +
                             size_text(usage.total) + " of " + size_text(limits.total) + " in all. They are kept for " + days +
                             " days, or less if they reach a limit\n");
}

// `restore` on its own. False, with `error`, if the saves can't be read.
bool list_saves(Term& term, Undo& undo, std::string& error) {
  std::vector<Undo::Point> points;
  // Save first, so the list starts with how things are now.
  if (!undo.save({"", "", "changes serane didn't make"}, error))
    term.styled(ansi::yellow, "the current files aren't saved: " + error + "\n");
  if (!undo.list(points, error)) return false;
  size_t shown = 0;
  for (size_t i = 0; i < points.size() && shown < kShownPoints; ++i) {
    // With no files, only something like a branch changed; such a save is shown if it is the first or last.
    if (points[i].files == 0 && i > 0 && i + 1 < points.size()) continue;
    print_point(term, points[i]);
    ++shown;
  }
  if (!undo.not_saved().empty()) {
    term.styled(ansi::dim, "not saved, so these can't be restored:\n");
    print_some(term, ansi::dim, {undo.not_saved().begin(), undo.not_saved().end()});
  }
  print_usage(term, undo);
  term.styled(ansi::dim, "restore <id> puts all files back as they were then\n");
  return true;
}

enum class Answer { Yes, No, Failed };

// Shows what restoring `id` would change, and asks whether to.
Answer confirm_restore(Term& term, Undo& undo, const std::string& id, std::string& error) {
  Undo::Result preview;
  if (!undo.restore(id, true, preview, error)) return Answer::Failed;
  if (preview.changed.empty() && preview.kept.empty()) {
    term.out("nothing has changed since then\n");
    return Answer::No;
  }
  term.out("this changes " + files_text(preview.changed.size()) + ":\n");
  print_some(term, ansi::dim, preview.changed);
  if (!can_ask_user()) {
    error = "confirming needs a terminal; use -y to restore without asking";
    return Answer::Failed;
  }
  discard_pending_input();
  term.styled(ansi::yellow, "restore them? ");
  term.styled(ansi::dim, "undo takes it back [y/N] ");
  std::string answer;
  const ReadResult r = read_line(answer);
  term.mark_line_start();
  if (r == ReadResult::Line && (answer == "y" || answer == "Y" || answer == "yes")) return Answer::Yes;
  term.out("nothing was changed\n");
  return Answer::No;
}

void print_result(Term& term, const std::string& name, const std::string& did, const Undo::Result& result) {
  term.out(did + (result.what.empty() ? "" : " \"" + clip_text(result.what, 80) + "\"") + ": " +
           files_text(result.changed.size()) + " put back\n");
  print_some(term, ansi::dim, result.changed);
  if (!result.kept.empty()) {
    term.styled(ansi::yellow, files_text(result.kept.size()) + " left as they are:\n");
    print_some(term, ansi::yellow, result.kept);
    if (name != "restore") term.styled(ansi::dim, "restore lists earlier saves, which have those files too\n");
  }
  if (!result.refs.empty()) {
    term.styled(ansi::yellow, "git changed too. serane only changes files, but git usually keeps these commits for a while:\n");
    print_some(term, ansi::yellow, result.refs);
  }
}

// What the model is told, so that it doesn't rely on what it read before.
std::string model_note(const std::string& did, const Undo::Result& result) {
  std::string note = "The user " + did + " file changes" + (result.what.empty() ? "" : " (\"" + result.what + "\")") +
                     ". The conversation wasn't changed, so what it says about these files may be wrong. Read them again "
                     "before relying on it: ";
  const size_t count = result.changed.size();
  for (size_t i = 0; i < std::min(count, kShownFiles); ++i) note += (i ? ", " : "") + result.changed[i];
  if (count > kShownFiles) note += ", and " + std::to_string(count - kShownFiles) + " more";
  return note;
}

}  // namespace

bool undo_command(Term& term, Undo& here, const std::string& name, const std::string& arg, bool ask, std::string& note) {
  note.clear();
  const std::unique_ptr<Undo> other = here.elsewhere();
  Undo& undo = other ? *other : here;
  if (other) term.styled(ansi::dim, "the last changes from this folder were saved for " + visible(undo.root()) + ", so this is for all of it\n");
  std::string error;
  const auto fail = [&] {
    term.styled(ansi::yellow, "can't " + name + ": " + error + "\n");
    return false;
  };
  const bool restoring = name == "restore";
  if (restoring && arg.empty()) return list_saves(term, undo, error) || fail();
  if (!restoring && !arg.empty()) {
    error = name + " doesn't take anything else";
    return fail();
  }
  if (restoring && ask) {
    const Answer answer = confirm_restore(term, undo, arg, error);
    if (answer == Answer::Failed) return fail();
    if (answer == Answer::No) return true;
  }
  Undo::Result result;
  const bool ok = name == "undo"   ? undo.undo(result, error)
                  : name == "redo" ? undo.redo(result, error)
                                   : undo.restore(arg, false, result, error);
  if (!ok && result.changed.empty() && result.kept.empty()) return fail();
  const std::string did = name == "undo" ? "undid" : name == "redo" ? "redid" : "restored";
  print_result(term, name, did, result);
  if (!ok) return fail();  // the files are back, but that couldn't be saved
  if (!result.changed.empty()) note = model_note(did, result);
  return true;
}

}  // namespace ax
