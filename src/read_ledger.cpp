#include "read_ledger.hpp"
#include "patch.hpp"

#include <algorithm>

namespace ax {

std::string ReadLedger::refuse_write(const std::string& name, const json::Value& input) const {
  const ToolContext context{cwd_, nullptr};
  if (name == "apply_patch") {
    for (const std::string& added : patch_added_paths(input))
      if (std::string no = refuse_replace(resolve_tool_path(context, added), "use *** Update File"); !no.empty())
        return no;
  } else if (name == "write_file") {
    return refuse_replace(tool_path(context, name, input), "use edit_file");
  }
  return "";
}

std::string ReadLedger::refuse_replace(const std::string& path, const std::string& instead) const {
  if (path.empty()) return "";
  const FileStamp now = stamp_of(path);
  if (now.size <= 0) return "";  // nothing there to lose
  const auto it = reads_.find(path);
  const Read* read = it == reads_.end() ? nullptr : &it->second;
  const bool same = read && read->stamp == now && (read->digest.empty() || file_digest(path) == read->digest);
  if (same && read->seen && !read->digest.empty()) return "";

  const std::string how = " with read_file first, then write it, or " + instead + ".";
  if (same && !read->seen && !read->lines.empty()) {
    if (read->lines.size() == 1 && read->lines.begin()->first == 1 && read->lines.begin()->second == read->total)
      return "Not written: line " + std::to_string(read->cut_line) + " of " + rel(path) +
             " is too long for read_file to show in full, so you haven't seen all of it. Instead, " + instead + ".";
    std::string ranges;
    for (const auto& [first, last] : read->lines) {
      if (!ranges.empty()) ranges += ", ";
      ranges += std::to_string(first) + "-" + std::to_string(last);
    }
    return "Not written: you have only read lines " + ranges + " of " + rel(path) + ", which has " +
           std::to_string(read->total) + ". Read the rest" + how;
  }
  const char* why = !read || same ? " already exists and you haven't read its current content."
                                  : " changed since you last read it.";
  return "Not written: " + rel(path) + why + " Read it" + how;
}

bool ReadLedger::after_read(const std::string& path, ToolResult& result, bool notes) {
  Read& read = reads_[path];
  const bool same_content = read.digest.empty() || result.file_digest.empty() || read.digest == result.file_digest;
  const bool changed = read.stamp != read_stamp_ || !same_content || read.stale;
  long first = result.first_line, last = result.last_line;
  // Unchanged lines read before are still in the conversation; showing them again would only add them to every
  // later request. Asking for exactly the same once more shows them.
  if (notes && !changed && result.total_lines > 0) {
    const bool covered = std::any_of(read.lines.begin(), read.lines.end(), [&](const auto& range) {
      return range.first <= first && range.second >= last;
    });
    const std::string lines = std::to_string(first) + "-" + std::to_string(last);
    const std::string key = path + ":" + lines;
    if (covered && key != not_shown_) {
      not_shown_ = key;
      result.text = "[serane] Not shown again: lines " + lines + " of " + rel(path) +
                    " haven't changed since you read them earlier in this conversation, so they are above. If you "
                    "really need them again, make the same call once more.";
      return true;
    }
  }
  not_shown_.clear();
  if (changed) read = Read{read_stamp_};
  if (!result.file_digest.empty()) read.digest = result.file_digest;
  if (read.seen || result.total_lines <= 0) return false;
  // Merge in the ranges this one overlaps or touches.
  for (auto it = read.lines.begin(); it != read.lines.end();) {
    if (it->first > last + 1 || it->second + 1 < first) {
      ++it;
      continue;
    }
    first = std::min(first, it->first);
    last = std::max(last, it->second);
    it = read.lines.erase(it);
  }
  read.lines[first] = last;
  read.total = result.total_lines;
  if (result.cut_line) read.cut_line = result.cut_line;
  read.seen = !read.cut_line && first == 1 && last == read.total;
  return false;
}

void ReadLedger::after_write(const std::string& path, bool whole_file, const std::string& digest) {
  const bool was_seen = whole_file || seen(path);  // an edit shows the model only the part it matched
  Read& read = reads_[path] = Read{stamp_of(path), false, was_seen};
  read.digest = digest;
}

bool ReadLedger::seen(const std::string& path) const {
  const auto it = reads_.find(path);
  return it != reads_.end() && it->second.seen;
}

std::vector<std::string> ReadLedger::take_stale() {
  std::vector<std::string> stale;
  for (auto& [path, read] : reads_) {
    if (read.stale) continue;
    const FileStamp now = stamp_of(path);
    if (now == read.stamp) continue;
    read = Read{now, true};
    stale.push_back(path);
  }
  for (const auto& path : stale) bus_->publish({EventKind::ReadStale, path});
  return stale;
}

bool ReadLedger::touched(const std::string& path) {
  const auto it = reads_.find(path);
  if (it == reads_.end()) return false;
  it->second = Read{stamp_of(path), true};
  return true;
}

void ReadLedger::forget_content() {
  not_shown_.clear();
  for (auto& [path, read] : reads_) read.forget();
}

void ReadLedger::forget_content(const std::string& path) {
  not_shown_.clear();
  if (const auto it = reads_.find(path); it != reads_.end()) it->second.forget();
}

void ReadLedger::clear() {
  reads_.clear();
  not_shown_.clear();
}

}  // namespace ax
