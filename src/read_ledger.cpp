#include "read_ledger.hpp"
#include "patch.hpp"

#include <algorithm>

namespace ax {

std::string ReadLedger::refuse_write(const std::string& name, const json::Value& input) const {
  if (name == "apply_patch") {
    for (const std::string& p : patch_added_paths(input))
      if (std::string no = refuse_replace(resolve_tool_path(ToolContext{cwd_, nullptr}, p), "use *** Update File"); !no.empty())
        return no;
    return "";
  }
  if (name != "write_file") return "";
  return refuse_replace(tool_path(ToolContext{cwd_, nullptr}, name, input), "use edit_file");
}

std::string ReadLedger::refuse_replace(const std::string& path, const std::string& instead) const {
  if (path.empty()) return "";
  const FileStamp now = stamp_of(path);
  if (now.size <= 0) return "";  // nothing there to lose
  auto it = reads_.find(path);
  const bool same = it != reads_.end() && it->second.stamp == now &&
                    (it->second.digest.empty() || file_digest(path) == it->second.digest);
  if (same && it->second.seen && !it->second.digest.empty()) return "";
  if (same && !it->second.seen && !it->second.lines.empty()) {
    const Read& r = it->second;
    if (r.lines.size() == 1 && r.lines.begin()->first == 1 && r.lines.begin()->second == r.total)
      return "Not written: line " + std::to_string(r.cut_line) + " of " + rel(path) +
             " is too long for read_file to show in full, so you haven't seen all of it. Instead, " + instead + ".";
    std::string ranges;
    for (const auto& [first, last] : r.lines)
      ranges += (ranges.empty() ? "" : ", ") + std::to_string(first) + "-" + std::to_string(last);
    return "Not written: you have only read lines " + ranges + " of " + rel(path) + ", which has " +
           std::to_string(r.total) + ". Read the rest with read_file first, then write it, or " + instead + ".";
  }
  const std::string why = it == reads_.end() || same
                              ? " already exists and you haven't read its current content."
                              : " changed since you last read it.";
  return "Not written: " + rel(path) + why + " Read it with read_file first, then write it, or " + instead + ".";
}

bool ReadLedger::after_read(const std::string& path, ToolResult& result, bool notes) {
  Read& r = reads_[path];
  bool repeat = false;
  const bool same_content = r.digest.empty() || result.file_digest.empty() || r.digest == result.file_digest;
  // Lines it read before, from a file that hasn't changed since, are still in the conversation: showing them
  // again would only add them to every later request. Asking for exactly the same again shows them, though.
  if (notes && r.stamp == read_stamp_ && same_content && !r.stale && result.total_lines > 0) {
    const long first = result.first_line, last = result.last_line;
    const bool covered = std::any_of(r.lines.begin(), r.lines.end(),
                                     [&](const auto& range) { return range.first <= first && range.second >= last; });
    const std::string key = path + ":" + std::to_string(first) + "-" + std::to_string(last);
    if (covered && key != not_shown_) {
      repeat = true;
      not_shown_ = key;
      result.text = "[pikachu] Not shown again: lines " + std::to_string(first) + "-" + std::to_string(last) + " of " + rel(path) +
                    " haven't changed since you read them earlier in this conversation, so they are above. If you "
                    "really need them again, make the same call once more.";
    }
  }
  if (repeat) return true;
  not_shown_.clear();
  if (r.stamp != read_stamp_ || !same_content || r.stale) r = Read{read_stamp_};
  if (!result.file_digest.empty()) r.digest = result.file_digest;
  if (!r.seen && result.total_lines > 0) {
    long first = result.first_line, last = result.last_line;
    // Join the ranges this one overlaps or touches.
    for (auto it = r.lines.begin(); it != r.lines.end();) {
      if (it->first > last + 1 || it->second + 1 < first) {
        ++it;
        continue;
      }
      first = std::min(first, it->first);
      last = std::max(last, it->second);
      it = r.lines.erase(it);
    }
    r.lines[first] = last;
    r.total = result.total_lines;
    if (result.cut_line) r.cut_line = result.cut_line;
    r.seen = !r.cut_line && first == 1 && last == r.total;
  }
  return false;
}

void ReadLedger::after_write(const std::string& path, bool whole_file, const std::string& digest) {
  // An edit shows the model only the part it matched.
  const bool was_seen = whole_file || seen(path);
  reads_[path] = Read{stamp_of(path), false, was_seen};
  reads_[path].digest = digest;
}

bool ReadLedger::seen(const std::string& path) const {
  auto it = reads_.find(path);
  return it != reads_.end() && it->second.seen;
}

std::vector<std::string> ReadLedger::take_stale() {
  std::vector<std::string> out;
  for (auto& [path, r] : reads_) {
    if (r.stale) continue;
    FileStamp now = stamp_of(path);
    if (now != r.stamp) {
      r = Read{now, true};
      out.push_back(path);
    }
  }
  for (const auto& path : out) bus_->publish({EventKind::ReadStale, path});
  return out;
}

bool ReadLedger::touched(const std::string& path) {
  auto it = reads_.find(path);
  if (it == reads_.end()) return false;
  it->second = Read{stamp_of(path), true, false};
  return true;
}

void ReadLedger::forget_content() {
  not_shown_.clear();
  for (auto& [path, r] : reads_) {
    r.seen = false;
    r.lines.clear();
    r.total = r.cut_line = 0;
  }
}

void ReadLedger::forget_content(const std::string& path) {
  not_shown_.clear();
  if (auto it = reads_.find(path); it != reads_.end()) {
    it->second.seen = false;
    it->second.lines.clear();
    it->second.total = it->second.cut_line = 0;
  }
}

void ReadLedger::clear() {
  reads_.clear();
  not_shown_.clear();
}

}  // namespace ax
