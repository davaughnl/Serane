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
  Parts parts([&](std::string s) {
    Point p;
    size_t line = 0;
    for (size_t pos = 0; pos < s.size(); ++line) {
      const size_t end = std::min(s.find('\n', pos), s.size());
      const std::string text_line = s.substr(pos, end - pos);
      pos = end + 1;
      auto value = [&](const char* key, std::string& to) {
        const std::string start = std::string("Ax-") + key + ": ";
        if (line > 3 && text_line.rfind(start, 0) == 0) to = text_line.substr(start.size());
      };
      if (line == 0) p.id = text_line;
      if (line == 1) p.parent = text_line.substr(0, text_line.find(' '));
      if (line == 2) p.when = static_cast<std::time_t>(std::atoll(text_line.c_str()));
      if (line == 3) p.what = text_line;
      std::string files;
      value("Kind", p.kind);
      value("Turn", p.turn);
      value("Of", p.of);
      value("Prompt", p.prompt);
      value("Files", files);
      if (!files.empty()) p.files = static_cast<size_t>(std::atoll(files.c_str()));
    }
    if (!p.id.empty()) out.push_back(std::move(p));
  });
  return git({"log", "-z", "--format=%H%n%P%n%ct%n%B", kRef}, "",
             [&](std::string_view t) { return parts.feed(t); }, error) && parts.feed(std::string_view("\0", 1));
}

bool Undo::read_meta(const std::string& commit, Meta& meta, std::string& error) const {
  meta = {};
  Parts parts([&](std::string s) {
    const size_t space = s.find(' ');
    if (s.empty()) return;
    if (s[0] == 'u') meta.left_out.insert(s.substr(1));
    if (space == std::string::npos) return;
    if (s[0] == 'm') meta.perms[s.substr(space + 1)] = static_cast<uint32_t>(std::strtoul(s.c_str() + 1, nullptr, 8));
    if (s[0] == 'r') meta.refs[s.substr(space + 1)] = s.substr(1, space - 1);
  });
  return git({"cat-file", "blob", commit + ":" + kMeta}, "", [&](std::string_view t) { return parts.feed(t); }, error);
}

bool Undo::diff(const std::string& from, const std::string& to, Changes& out, std::string& error) const {
  out.clear();
  Meta before, after;
  if (!read_meta(from, before, error) || !read_meta(to, after, error)) return false;
  // Two parts for each: ":<mode> <mode> <blob> <blob> <status>" and the path.
  std::string head;
  Parts parts([&](std::string s) {
    if (head.empty()) {
      head = std::move(s);
      return;
    }
    Change c;
    c.before = {head.substr(1, 6), head.substr(15, 40), 0};
    c.after = {head.substr(8, 6), head.substr(56, 40), 0};
    for (File* f : {&c.before, &c.after})
      if (f->mode == "000000") *f = {};
    head.clear();
    if (s != kMeta) out[s] = std::move(c);
  });
  if (!git({"diff-tree", "-r", "-z", "--raw", "--no-abbrev", "--no-renames", from, to}, "",
           [&](std::string_view t) { return parts.feed(t); }, error))
    return false;

  // Files whose permissions alone changed.
  std::set<std::string> perms;
  for (const auto* m : {&before, &after})
    for (const auto& [path, perm] : m->perms) {
      const auto a = before.perms.find(path), b = after.perms.find(path);
      if ((a == before.perms.end() || b == after.perms.end() || a->second != b->second) && !out.count(path)) perms.insert(path);
    }
  if (!perms.empty()) {
    Parts tree([&](std::string s) {  // "<mode> blob <id>\t<path>"
      const size_t tab = s.find('\t');
      if (tab == std::string::npos || tab < 52 || !perms.count(s.substr(tab + 1))) return;
      const File f{s.substr(0, 6), s.substr(12, 40), 0};
      out[s.substr(tab + 1)] = {f, f};
    });
    if (!git({"ls-tree", "-r", "-z", to}, "", [&](std::string_view t) { return tree.feed(t); }, error)) return false;
  }
  for (auto& [path, c] : out) {
    auto perm = [&path = path](const Meta& m, File& f) {
      const auto it = m.perms.find(path);
      f.perm = f.mode.empty() || it == m.perms.end() ? default_perm(f.mode) : it->second;
    };
    perm(before, c.before);
    perm(after, c.after);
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
  const Stamp now{static_cast<uint32_t>(st.st_mode), static_cast<int64_t>(st.st_size), ns(st, false), ns(st, true),
                  static_cast<uint64_t>(st.st_ino)};
  return now == it->second ? "" : "it has just changed";
}

std::string Undo::remove_file(const std::string& path) {
  struct stat st {};
  bool exists = false;
  std::map<std::string, bool> folders;
  if (!real_parents(path, folders)) return "its folder has changed";
  if (std::string why = unchanged(path, st, exists); !why.empty()) return why;
  if (!exists) return "";
  if (unlink((root_ + "/" + path).c_str()) != 0) return std::strerror(errno);
  // Folders that are empty now; rmdir leaves any others.
  for (size_t end = path.rfind('/'); end != std::string::npos && end > 0; end = path.rfind('/', end - 1))
    if (root_ + "/" + path.substr(0, end) == cwd_ || rmdir((root_ + "/" + path.substr(0, end)).c_str()) != 0) break;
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

  std::string error;
  const mode_t perm = static_cast<mode_t>(f.perm);
  if (exists && S_ISREG(st.st_mode) && !is_link(f.mode)) {  // keeps its owner, ACL and extended attributes
    if (!(st.st_mode & 0200) && chmod(full.c_str(), (st.st_mode & 07777) | 0200) != 0) return std::strerror(errno);
    const bool ok = write_all(full, content, error);
    chmod(full.c_str(), ok ? perm : st.st_mode & 07777);
    return ok ? "" : error;
  }
  const std::string tmp = full.substr(0, full.rfind('/')) + "/.pikachu-tmp-" + new_turn();
  if (is_link(f.mode)) {
    if (symlink(content.c_str(), tmp.c_str()) != 0) return std::strerror(errno);
  } else {
    // Only this user can read it until it has its own permissions.
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return std::strerror(errno);
    bool ok = true;
    for (size_t done = 0; ok && done < content.size();) {
      const ssize_t n = write(fd, content.data() + done, content.size() - done);
      if (n > 0) done += static_cast<size_t>(n);
      else if (n == 0 || errno != EINTR) ok = false;
    }
    ok = ok && fchmod(fd, perm) == 0 && (fsync(fd) == 0 || errno == EINVAL || errno == ENOTSUP);
    const int why = errno;
    close(fd);
    if (!ok) {
      unlink(tmp.c_str());
      return std::strerror(why);
    }
  }
  // If nothing was there, don't replace something that appeared since.
  const bool placed = exists                                  ? rename(tmp.c_str(), full.c_str()) == 0
                      : link(tmp.c_str(), full.c_str()) == 0 ? (unlink(tmp.c_str()), true)
                      : errno == EEXIST                      ? false
                                                             : rename(tmp.c_str(), full.c_str()) == 0;
  if (placed) return "";
  const int why = errno;
  unlink(tmp.c_str());
  return why == EEXIST ? "something has just been put there" : std::strerror(why);
}

// The current files must have just been saved. `current` has an entry for each wanted file that exists.
void Undo::apply(const std::map<std::string, File>& wanted, const std::map<std::string, File>& current, Result& result) {
  auto done = [&](const std::string& path, const std::string& why) {
    if (why.empty()) result.changed.push_back(path);
    else result.kept.push_back(path + ": " + why);
  };
  std::vector<std::pair<std::string, File>> writes;
  std::string blobs;
  // Removed first, because a folder may have to become a file. Deepest first.
  for (auto it = wanted.rbegin(); it != wanted.rend(); ++it) {
    const auto& [path, f] = *it;
    if (f.mode.empty()) {
      done(path, remove_file(path));
      continue;
    }
    const auto now = current.find(path);
    if (now != current.end() && now->second.blob == f.blob && !is_link(f.mode) && !is_link(now->second.mode)) {
      struct stat st {};
      bool exists = false;
      std::map<std::string, bool> folders;
      std::string why = real_parents(path, folders) ? unchanged(path, st, exists) : "its folder has changed";
      if (why.empty() && (!exists || chmod((root_ + "/" + path).c_str(), static_cast<mode_t>(f.perm)) != 0))
        why = std::strerror(errno);
      done(path, why);
      continue;
    }
    writes.push_back(*it);
    blobs += f.blob + "\n";
  }
  if (writes.empty()) return;

  // For each: "<id> blob <size>\n", the content and "\n".
  size_t next = 0;
  std::string buf;
  size_t size = 0;
  bool in_content = false;
  std::string error;
  const bool ok = git({"cat-file", "--batch"}, blobs, [&](std::string_view text) {
    buf.append(text);
    for (;;) {
      if (!in_content) {
        const size_t end = buf.find('\n');
        if (end == std::string::npos) return true;
        const std::string head = buf.substr(0, end);
        buf.erase(0, end + 1);
        if (next >= writes.size() || head.rfind(writes[next].second.blob + " blob ", 0) != 0) return false;
        size = static_cast<size_t>(std::strtoull(head.c_str() + head.rfind(' ') + 1, nullptr, 10));
        in_content = true;
      }
      if (buf.size() < size + 1) return true;
      const std::string content = buf.substr(0, size);
      buf.erase(0, size + 1);
      in_content = false;
      const auto& [path, f] = writes[next++];
      done(path, write_file(path, f, content));
    }
  }, error);
  for (; next < writes.size(); ++next) done(writes[next].first, "its saved copy can't be read" + (ok ? "" : " (" + error + ")"));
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

  auto name = [](const std::string& ref) {
    return ref.rfind("refs/heads/", 0) == 0 ? "branch " + ref.substr(11)
           : ref.rfind("refs/tags/", 0) == 0 ? "tag " + ref.substr(10)
                                             : std::string("the latest stash");
  };
  for (const auto& [ref, id] : before.refs) {
    const auto it = now.refs.find(ref);
    if (it == now.refs.end()) result.refs.push_back(name(ref) + " was at " + id.substr(0, 12) + ", and is gone");
    else if (it->second != id) result.refs.push_back(name(ref) + " was at " + id.substr(0, 12) + ", and is now at " + it->second.substr(0, 12));
  }
  return true;
}

bool Undo::undo(Result& result, std::string& error) {
  const auto held = lock(error);
  std::vector<Point> points;
  if (!held || !save_locked({"", "", "changes pikachu didn't make"}, "outside", "", error, nullptr, nullptr) || !list_locked(points, error))
    return false;
  std::reverse(points.begin(), points.end());
  std::vector<std::string> done;
  for (const Point& p : points) {
    if (p.parent.empty()) continue;  // what it changed isn't known
    const std::string& turn = p.kind == "step" ? p.turn : p.of;
    if (p.kind == "undo") done.erase(std::remove(done.begin(), done.end(), turn), done.end());
    else if (((p.kind == "step" && p.files > 0) || p.kind == "redo") && std::find(done.begin(), done.end(), turn) == done.end())
      done.push_back(turn);
  }
  if (done.empty()) {
    error = "there is nothing to undo";
    return false;
  }
  // Skip any whose changes are already gone.
  for (;; done.pop_back()) {
    std::vector<Point> steps;
    for (const Point& p : points)
      if (p.kind == "step" && p.turn == done.back() && !p.parent.empty()) steps.push_back(p);
    result = {};
    if (!steps.empty()) result.what = steps[0].prompt;
    if (!steps.empty() && !revert(steps, result, error)) return false;
    if (!result.changed.empty() || !result.kept.empty()) break;
    if (done.size() == 1) {
      error = "there is nothing left to undo";
      return false;
    }
  }
  return save_locked({"", result.what, "undo"}, "undo", done.back(), error, nullptr, nullptr);
}

bool Undo::redo(Result& result, std::string& error) {
  const auto held = lock(error);
  std::vector<Point> points;
  if (!held || !save_locked({"", "", "changes pikachu didn't make"}, "outside", "", error, nullptr, nullptr) || !list_locked(points, error))
    return false;
  std::reverse(points.begin(), points.end());
  std::vector<Point> undone;
  for (const Point& p : points) {
    if (p.parent.empty()) continue;
    if (p.kind == "undo") undone.push_back(p);
    if (p.kind == "step" && p.files > 0) undone.clear();
    if (p.kind == "redo")
      undone.erase(std::remove_if(undone.begin(), undone.end(), [&](const Point& u) { return u.of == p.of; }), undone.end());
  }
  if (undone.empty()) {
    error = "there is nothing to redo";
    return false;
  }
  const Point last = undone.back();
  result.what = last.prompt;
  if (!revert({last}, result, error)) return false;
  result.refs.clear();
  return save_locked({"", result.what, "redo"}, "redo", last.of, error, nullptr, nullptr);
}

bool Undo::restore(const std::string& id, bool preview, Result& result, std::string& error) {
  const auto held = lock(error);
  std::vector<Point> points;
  if (!held || !save_locked({"", "", "changes pikachu didn't make"}, "outside", "", error, nullptr, nullptr) || !list_locked(points, error))
    return false;
  const Point* target = nullptr;
  for (const Point& p : points) {
    if (id.size() < 4 || p.id.rfind(id, 0) != 0) continue;
    if (target) {
      error = id + " could be more than one save; use more of its id";
      return false;
    }
    target = &p;
  }
  if (!target) {
    error = "there is no save " + id;
    return false;
  }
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

}  // namespace

bool undo_command(Term& term, Undo& here, const std::string& name, const std::string& arg, bool ask, std::string& note) {
  note.clear();
  const std::unique_ptr<Undo> other = here.elsewhere();
  Undo& undo = other ? *other : here;
  if (other) term.styled(ansi::dim, "the last changes from this folder were saved for " + visible(undo.root()) + ", so this is for all of it\n");
  std::string error;
  auto fail = [&] {
    term.styled(ansi::yellow, "can't " + name + ": " + error + "\n");
    return false;
  };
  Undo::Result result;
  if (name == "restore" && arg.empty()) {
    std::vector<Undo::Point> points;
    // Save first, so the list starts with how things are now.
    if (!undo.save({"", "", "changes pikachu didn't make"}, error))
      term.styled(ansi::yellow, "the current files aren't saved: " + error + "\n");
    if (!undo.list(points, error)) return fail();
    size_t shown = 0;
    for (size_t i = 0; i < points.size() && shown < kShownPoints; ++i) {
      const Undo::Point& p = points[i];
      if (p.files == 0 && i + 1 < points.size() && i > 0) continue;  // only something like a branch changed
      char when[32];
      std::strftime(when, sizeof when, "%Y-%m-%d %H:%M", std::localtime(&p.when));
      term.styled(ansi::bold, p.id.substr(0, 8));
      term.styled(ansi::dim, std::string("  ") + when + "  ");
      term.out("after " + p.what);
      if (!p.prompt.empty() && p.prompt != p.what) term.styled(ansi::dim, "  (" + clip_text(p.prompt, 60) + ")");
      if (p.files > 0) term.styled(ansi::dim, "  " + files_text(p.files));
      term.out("\n");
      ++shown;
    }
    if (!undo.not_saved().empty()) {
      term.styled(ansi::dim, "not saved, so these can't be restored:\n");
      print_some(term, ansi::dim, {undo.not_saved().begin(), undo.not_saved().end()});
    }
    const Undo::Limits limits = Undo::limits();
    const Undo::Usage usage = undo.usage();
    char days[32];
    std::snprintf(days, sizeof days, "%g", static_cast<double>(limits.seconds) / static_cast<double>(kDay));
    term.styled(ansi::dim, "saves use " + size_text(usage.project) + " of " + size_text(limits.project) + " for this project, and " +
                               size_text(usage.total) + " of " + size_text(limits.total) + " in all. They are kept for " + days +
                               " days, or less if they reach a limit\n");
    term.styled(ansi::dim, "restore <id> puts all files back as they were then\n");
    return true;
  }
  if (!arg.empty() && name != "restore") {
    error = name + " doesn't take anything else";
    return fail();
  }
  if (name == "restore" && ask) {
    if (!undo.restore(arg, true, result, error)) return fail();
    if (result.changed.empty() && result.kept.empty()) {
      term.out("nothing has changed since then\n");
      return true;
    }
    term.out("this changes " + files_text(result.changed.size()) + ":\n");
    print_some(term, ansi::dim, result.changed);
    if (!can_ask_user()) {
      error = "confirming needs a terminal; use -y to restore without asking";
      return fail();
    }
    discard_pending_input();
    term.styled(ansi::yellow, "restore them? ");
    term.styled(ansi::dim, "undo takes it back [y/N] ");
    std::string answer;
    const ReadResult r = read_line(answer);
    term.mark_line_start();
    if (r != ReadResult::Line || (answer != "y" && answer != "Y" && answer != "yes")) {
      term.out("nothing was changed\n");
      return true;
    }
    result = {};
  }
  const bool ok = name == "undo"   ? undo.undo(result, error)
                  : name == "redo" ? undo.redo(result, error)
                                   : undo.restore(arg, false, result, error);
  if (!ok && result.changed.empty() && result.kept.empty()) return fail();
  const std::string did = name == "undo" ? "undid" : name == "redo" ? "redid" : "restored";
  term.out(did + (result.what.empty() ? "" : " \"" + clip_text(result.what, 80) + "\"") + ": " +
           files_text(result.changed.size()) + " put back\n");
  print_some(term, ansi::dim, result.changed);
  if (!result.kept.empty()) {
    term.styled(ansi::yellow, files_text(result.kept.size()) + " left as they are:\n");
    print_some(term, ansi::yellow, result.kept);
    if (name != "restore") term.styled(ansi::dim, "restore lists earlier saves, which have those files too\n");
  }
  if (!result.refs.empty()) {
    term.styled(ansi::yellow, "git changed too. pikachu only changes files, but git usually keeps these commits for a while:\n");
    print_some(term, ansi::yellow, result.refs);
  }
  if (!ok) return fail();  // the files are back, but that couldn't be saved
  if (!result.changed.empty()) {
    note = "The user " + did + " file changes" + (result.what.empty() ? "" : " (\"" + result.what + "\")") +
           ". The conversation wasn't changed, so what it says about these files may be wrong. Read them again before relying on it: ";
    for (size_t i = 0; i < std::min(result.changed.size(), kShownFiles); ++i) note += (i ? ", " : "") + result.changed[i];
    if (result.changed.size() > kShownFiles) note += ", and " + std::to_string(result.changed.size() - kShownFiles) + " more";
  }
  return true;
}

}  // namespace ax
