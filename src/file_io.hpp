// Reading files, and replacing them without losing data.
#pragma once

#include <filesystem>
#include <functional>
#include <string>

namespace ax {

// Reads all of a file of at most 16 MB. Says why not in `error`.
// Whole file, or "" if it can't be read. No size cap: for config-sized files the caller trusts.
std::string read_text_or_empty(const std::filesystem::path& p);
bool try_read_text(const std::filesystem::path& p, std::string& out);
bool read_all(const std::filesystem::path& p, std::string& out, std::string& error);
// Follows symlinks at the end of `p`, even to a file that doesn't exist yet. False for a loop or an unreadable link.
bool follow_links(std::filesystem::path& p);
// Replaces or creates a file, and its parent folders. If this fails, the old content is still there,
// except that `error` says so if a file that had to be overwritten in place couldn't be restored.
bool write_all(const std::string& path, const std::string& data, std::string& error,
               const std::function<std::string()>& before_replace = {});
// The current content of a file, or false if it can't be read.
bool current_text(const std::string& abs_path, std::string& out);

}  // namespace ax
