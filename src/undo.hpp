// Saves the files in a project around everything that may change them, so any of it can be undone.
//
// They are saved as commits in a git repository of ax's own, one per project, in ~/.pikachu/undo. The
// project's repository, if it has one, is only read: its index, commits, branches and hooks are left
// alone. Files are saved exactly as they are: the project's .gitattributes can't convert them or run
// filters, and no git configuration but ax's is used for saving.
//
// Saved: everything git lists in the project, in repositories inside it too, and single ignored files
// such as .env. Not saved: ignored folders such as node_modules, big files, files that can't be read,
// and empty folders. Every save also lists what it left out, so that a file missing from it is only
// taken for one that didn't exist if it would have been saved.
//
// Restoring never loses anything that isn't saved. It saves the current files first, and leaves alone
// any file that isn't as it was then.
//
// Old saves are dropped, so this can't fill the disk; see clean_up(). Each save is a commit whose parent
// is the one before. Dropping the oldest makes a later save git's shallow boundary, as if it were the first,
// so the ones that are kept don't change. That save stays as what the next one is compared with.
#pragma once

#include <sys/stat.h>

#include <atomic>
#include <cstdint>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "rpc.hpp"

namespace ax {

class Term;

class Undo {
 public:
  explicit Undo(std::string cwd) : cwd_(std::move(cwd)) {}

  // What a save is of. With a turn, the changes since the last save are that turn's; without one,
  // ax didn't make them, or didn't see them made.
  struct Mark {
    std::string turn, prompt, what;
  };
  // Saves the project's files if they have changed, and adds the changed ones to `changed`.
  bool save(const Mark& mark, std::string& error, const std::atomic<bool>* cancel = nullptr,
            std::set<std::string>* changed = nullptr);
  // Whether nothing has been saved for this project, so the first save may take a while.
  bool is_first();
  static std::string new_turn();
  // Starts clean_up() in another process if it's time to. That carries on if ax exits, but stops when
  // the saves are needed, so nothing has to wait for it unless there is twice as much as there should be.
  void tidy();
  // Packs this project's saves, and drops the oldest if they are too old or take up too much space.
  // Also deletes what is saved for other projects, if it hasn't been used for that long or there is
  // too much in all. Does nothing if another ax is using this project's saves.
  bool clean_up(std::string& error);

  // How much may be kept. $PIKACHU_UNDO_GB and $PIKACHU_UNDO_DAYS change it.
  struct Limits {
    int64_t total = 0, project = 0;  // bytes
    int64_t seconds = 0;
  };
  static Limits limits();
  struct Usage {
    int64_t project = 0, total = 0;  // bytes on disk
  };
  Usage usage();

  struct Point {
    std::string id, parent, kind, turn, of, prompt, what;
    std::time_t when = 0;
    size_t files = 0;  // how many changed since the one before
  };
  // Where a list of saves, the oldest first, can be cut: the indexes of saves that can become the first one.
  // It never splits a turn, or a turn from its undo or redo, and always keeps the latest few.
  static std::vector<size_t> cuts(const std::vector<Point>& points);

  // Every save, the newest first.
  bool list(std::vector<Point>& out, std::string& error);

  struct Result {
    std::string what;                  // what was undone, redone or restored
    std::vector<std::string> changed;  // files that were put back
    std::vector<std::string> kept;     // files that weren't, and why
    std::vector<std::string> refs;     // branches, tags and stashes that differ; ax doesn't change them
  };
  // Puts back the files that the latest turn not already undone had changed. Files that have
  // changed again since are kept.
  bool undo(Result& result, std::string& error);
  // Takes back the latest undo, unless another turn has changed files since.
  bool redo(Result& result, std::string& error);
  // Makes all the project's files what they were at a save. undo() takes it back.
  // With `preview`, only says which files would change.
  bool restore(const std::string& id, bool preview, Result& result, std::string& error);

  // The saves with the last turn that changed files from this folder, if they aren't the ones used
  // here now. That is so if the project's root has changed since, such as when its .git was deleted.
  std::unique_ptr<Undo> elsewhere();
  const std::string& root() const { return root_; }

  // What the last save left out.
  const std::set<std::string>& not_saved() const { return last_.left_out; }

 private:
  struct Stamp {
    uint32_t mode = 0;
    int64_t size = 0, mtime = 0, ctime = 0;
    uint64_t ino = 0;
    bool operator==(const Stamp& o) const {
      return mode == o.mode && size == o.size && mtime == o.mtime && ctime == o.ctime && ino == o.ino;
    }
  };
  struct Scan {
    std::map<std::string, Stamp> files;
    std::set<std::string> left_out;  // files, and folders with all that is in them
    std::string refs, tip;
    std::set<std::string> in_index;
    int64_t bytes = 0;
    std::set<std::pair<uint64_t, uint64_t>> inodes;
    std::map<std::string, bool> folders;  // whether each is a real folder, and not a link
    bool ignores_case = false;            // the disk does, so git may list names that aren't quite right
    std::map<std::string, std::set<std::string>> names;  // what is in each folder
    std::map<std::string, std::string> real_dirs;        // each folder that git lists, as it is on disk
  };
  // A file as it was saved. Git only keeps whether it can be run, so `perm` is kept apart.
  struct File {
    std::string mode, blob;  // "" if it didn't exist
    uint32_t perm = 0;
    bool operator==(const File& o) const { return mode == o.mode && blob == o.blob && perm == o.perm; }
    bool operator!=(const File& o) const { return !(*this == o); }
  };
  // What isn't in the files themselves; see kMeta.
  struct Meta {
    std::map<std::string, uint32_t> perms;  // only unusual ones
    std::set<std::string> left_out;
    std::map<std::string, std::string> refs;
  };
  struct Change {
    File before, after;
    bool mixed = false;           // something else changed it in between
    bool known_missing = true;    // if it didn't exist before: whether that is certain
  };
  using Changes = std::map<std::string, Change>;

  class Lock;
  using Sink = std::function<bool(std::string_view)>;

  // Gets the saves ready and locks them.
  std::unique_ptr<Lock> lock(std::string& error, const std::atomic<bool>* cancel = nullptr);
  bool clean_project(const Lock& lock, const Limits& limits, const std::atomic<bool>& cancel, std::string& error);
  bool cut(const std::vector<Point>& points, size_t first, std::string& error);
  void clean_others(const Limits& limits) const;

  bool open(std::string& error);
  bool prepare(std::string& error);
  EnvList env() const;
  bool git(const std::vector<std::string>& args, const std::string& input, const Sink& sink, std::string& error,
           const std::atomic<bool>* cancel = nullptr, bool ours = true) const;
  bool git(const std::vector<std::string>& args, const std::string& input, std::string& output, std::string& error,
           const std::atomic<bool>* cancel = nullptr, bool ours = true) const;

  bool scan(Scan& s, std::string& error, const std::atomic<bool>* cancel);
  bool scan_repo(Scan& s, const std::string& prefix, int depth, std::string& error, const std::atomic<bool>* cancel);
  std::string real_name(Scan& s, const std::string& dir, const std::string& name) const;
  std::string real_path(Scan& s, const std::string& path) const;
  void add(Scan& s, const std::string& listed, bool ignored, std::vector<std::string>& repos) const;
  bool real_parents(const std::string& path, std::map<std::string, bool>& folders) const;

  bool save_locked(const Mark& mark, const std::string& kind, const std::string& of, std::string& error,
                   const std::atomic<bool>* cancel, std::set<std::string>* changed);
  bool list_locked(std::vector<Point>& out, std::string& error) const;
  bool read_meta(const std::string& commit, Meta& meta, std::string& error) const;
  bool diff(const std::string& from, const std::string& to, Changes& out, std::string& error) const;
  // Undoes the changes made by these saves, the oldest first.
  bool revert(const std::vector<Point>& points, Result& result, std::string& error);
  void apply(const std::map<std::string, File>& wanted, const std::map<std::string, File>& current, Result& result);
  std::string remove_file(const std::string& path);                                    // why not, or ""
  std::string write_file(const std::string& path, const File& f, const std::string& content);  // why not, or ""
  std::string unchanged(const std::string& path, struct stat& st, bool& exists) const;         // why it isn't, or ""

  std::string cwd_, root_, dir_;
  std::string problem_;  // why it can't be used here
  bool ready_ = false;
  std::string shallow_;  // a file to use instead of git's own list of boundaries

  // The last save, to notice quickly that nothing has changed.
  Scan last_;
  std::string last_meta_, last_tip_;
  Stamp last_index_;
};

// Runs /undo, /redo or /restore (without the slash). `ask` is whether to confirm a restore.
// If files changed, `note` says which, for the model. Returns false if it failed.
bool undo_command(Term& term, Undo& here, const std::string& name, const std::string& arg, bool ask, std::string& note);

}  // namespace ax
