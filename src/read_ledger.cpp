#include "read_ledger.hpp"
#include "patch.hpp"

#include <algorithm>

namespace ax {
namespace {

using Ranges = std::map<long, long>;  // first line -> last, neither overlapping nor touching

std::string span(long first, long last) { return std::to_string(first) + "-" + std::to_string(last); }

std::string list(const Ranges& ranges) {
  std::string out;
  for (const auto& [first, last] : ranges) out += (out.empty() ? "" : ", ") + span(first, last);
  return out;
}

bool covers(const Ranges& ranges, long first, long last) {
  return std::any_of(ranges.begin(), ranges.end(),
                     [&](const auto& range) { return range.first <= first && range.second >= last; });
}

// Adds a range, taking in those it overlaps or touches.
void merge(Ranges& ranges, long first, long last) {
  for (auto it = ranges.begin(); it != ranges.end();) {
    if (it->first > last + 1 || it->second + 1 < first) {
      ++it;
      continue;
    }
    first = std::min(first, it->first);
    last = std::max(last, it->second);
    it = ranges.erase(it);
  }
  ranges[first] = last;
}

}  // namespace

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
  if (!same || read->seen || read->lines.empty()) {
    const char* why = !read || same ? " already exists and you haven't read its current content."
                                    : " changed since you last read it.";
    return "Not written: " + rel(path) + why + " Read it" + how;
  }
  // Every line was asked for, so what is missing is the rest of a line too long to show.
  if (read->lines == Ranges{{1, read->total}})
    return "Not written: line " + std::to_string(read->cut_line) + " of " + rel(path) +
           " is too long for read_file to show in full, so you haven't seen all of it. Instead, " + instead + ".";
  return "Not written: you have only read lines " + list(read->lines) + " of " + rel(path) + ", which has " +
         std::to_string(read->total) + ". Read the rest" + how;
}

bool ReadLedger::after_read(const std::string& path, ToolResult& result, bool notes) {
  Read& read = reads_[path];
  const bool same_content = read.digest.empty() || result.file_digest.empty() || read.digest == result.file_digest;
  const bool changed = read.stamp != read_stamp_ || !same_content || read.stale;
  const long first = result.first_line, last = result.last_line;
  // Unchanged lines read before are still in the conversation; showing them again would only add them to every
  // later request. Asking for exactly the same once more shows them.
  if (notes && !changed && result.total_lines > 0 && covers(read.lines, first, last)) {
    const std::string lines = span(first, last);
    if (const std::string key = path + ":" + lines; key != not_shown_) {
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
  merge(read.lines, first, last);
  read.total = result.total_lines;
  if (result.cut_line) read.cut_line = result.cut_line;
  read.seen = !read.cut_line && read.lines == Ranges{{1, read.total}};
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
