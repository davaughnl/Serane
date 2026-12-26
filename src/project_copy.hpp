// A private copy of the project for an agent whose own tools serane can't limit (see agent_task.hpp). It works
// there, and only changes to the files its task names are taken back.
//
// The copy is a git clone sharing the project's objects, without a remote, holding the files as they are now,
// uncommitted changes included, ignored files excluded. It keeps changes apart but is no sandbox: a program naming a path outside the copy still reaches it.
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace ax {

class ProjectCopy {
 public:
  ProjectCopy() = default;
  ~ProjectCopy();  // deletes the copy
  ProjectCopy(const ProjectCopy&) = delete;
  ProjectCopy& operator=(const ProjectCopy&) = delete;

  // Copies the git repository `cwd` is in.
  bool create(const std::string& cwd, const std::atomic<bool>& cancel, std::string& error);
  const std::string& cwd() const { return cwd_; }  // the copy's counterpart of the project's cwd
  const std::string& root() const { return copy_; }

  struct Change {
    std::string path;            // absolute, in the project
    std::string content;         // what the file holds now, unless it was deleted
    bool deleted = false, executable = false;
    std::string problem;         // why it can't be taken back, or ""
  };
  // Splits what changed in the copy: inside `files` (canonical absolute project paths, folders covering their
  // contents) into `in`, and elsewhere into `outside`, relative to the repository.
  bool changes(const std::vector<std::string>& files, std::vector<Change>& in, std::vector<std::string>& outside,
               std::string& error) const;
  // Makes one change in the project, unless the file there has changed since it was copied.
  bool take_back(const Change& change, std::string& error) const;

 private:
  struct Entry {
    std::string digest;  // of a regular file's bytes; "" for a symlink
    uintmax_t size = 0;  // and as it was right after copying, to see cheaply what changed
    std::filesystem::file_time_type time;
  };
  // The steps of create().
  bool find_repository(const std::string& cwd, const std::atomic<bool>& cancel, std::string& here, std::string& error);
  bool make_temp(std::string& error);
  bool clone(const std::atomic<bool>& cancel, std::string& error);
  bool copy_files(const std::set<std::string>& files, const std::atomic<bool>& cancel, std::string& error);

  // A quick look, by size and time, at whether a file differs from its copy.
  bool looks_changed(const std::string& rel) const;
  Change describe_change(const std::string& rel) const;
  // Whether `now` holds what was copied for `rel`; for a file that wasn't there, that it still isn't.
  bool same_as_copied(const std::string& rel, const std::filesystem::path& now) const;

  std::string root_, copy_, cwd_, temp_;
  std::map<std::string, Entry> entries_;  // by path in the repository
};

}  // namespace ax
