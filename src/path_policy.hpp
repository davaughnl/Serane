// Which paths hold secrets or lie outside the workspace, for approvals.
#pragma once

#include <filesystem>
#include <string>

namespace ax {

// Whether reading `p` needs approval: a secret file, or anything outside cwd once symlinks are followed, except
// dependency source if `dependencies` is set. With `outside`, paths outside cwd are fine too, except private files in
// the home folder. With must_exist, a path that isn't there never asks. Files directly in log_dir never ask.
bool sensitive_path(const std::filesystem::path& p, const std::string& cwd, bool must_exist, const std::string& log_dir = "",
                    bool dependencies = true, bool outside = false);
// Search checks every file: the folder half of sensitive_path (secret folder names, or the folder
// resolves outside cwd), memoized by the caller per folder, plus the file-name half.
bool sensitive_folder(const std::filesystem::path& abs_dir, const std::string& cwd);
bool secret_file_name(const std::string& parent_name, const std::string& name);
// Whether "always" may cover writing to `path`: an ordinary, unhidden, non-secret file in cwd once links are followed.
bool ordinary_write(const std::string& path, const std::string& cwd);
// Whether a command may delete, rename or replace `path` without asking, leaving the rest to undo: an unhidden,
// non-secret entry in cwd that isn't cwd itself. A link at the end is the entry, not what it leads to.
bool removable_path(const std::string& path, const std::string& cwd);
// Whether `path` is in a temporary folder (/tmp or $TMPDIR) once links are followed, and not the folder itself.
bool temp_path(const std::string& path);
// Whether reading this file needs approval: it usually holds secrets, or is outside
// cwd once symlinks are followed. False if it doesn't exist.
bool sensitive_file(const std::string& path, const std::string& cwd);

}  // namespace ax
