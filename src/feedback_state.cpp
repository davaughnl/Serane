// Keeps the latest result of each check. Unresolved failures outlast and outrank everything else.
#include "feedback_state.hpp"

#include <algorithm>
#include <filesystem>
#include <vector>

#include "digest.hpp"
#include "tools.hpp"
#include "util.hpp"

namespace ax {
namespace {

constexpr size_t kMaxEntries = 32, kMaxNote = 1800, kSummaryBytes = 4000;

bool failed(const FeedbackEvidence& e) { return e.status == CheckStatus::Failed; }

CheckStatus status_from(const std::string& name) {
  for (auto status : {CheckStatus::Passed, CheckStatus::Failed, CheckStatus::Skipped, CheckStatus::TimedOut,
                      CheckStatus::Cancelled, CheckStatus::Stale})
    if (name == check_status_name(status)) return status;
  return CheckStatus::Skipped;
}

}  // namespace

std::string snapshot_revision(const Snapshot& snapshot) {
  if (!snapshot.ok) return "";
  Sha256 digest;
  for (const auto& [path, stamp] : snapshot.files) {
    std::string record = std::to_string(path.size()) + ":" + path;
    for (const auto& field : {std::to_string(stamp.mtime_ns), std::to_string(stamp.ctime_ns),
                              std::to_string(stamp.size), std::to_string(stamp.mode), std::to_string(stamp.inode),
                              std::to_string(stamp.device)})
      record += ":" + field;
    digest.update(record + "\n");
  }
  return hex_encode(digest.finish());
}

void FeedbackState::record(FeedbackEvidence evidence) {
  if (evidence.key.empty() || evidence.key.size() > 8192) return;
  // An inconclusive rerun doesn't resolve an earlier failure.
  if (const auto old = entries_.find(evidence.key);
      old != entries_.end() && failed(old->second) && evidence.status != CheckStatus::Passed && !failed(evidence)) {
    evidence.last_failure = old->second.last_failure.empty() ? old->second.note : old->second.last_failure;
    evidence.note += "\nPrevious unresolved finding: " + evidence.last_failure;
    evidence.status = CheckStatus::Failed;
    evidence.stale = true;
  }
  if (failed(evidence) && evidence.last_failure.empty()) evidence.last_failure = evidence.note;
  evidence.last_failure = clip_text(evidence.last_failure, 1200);
  evidence.note = clip_text(evidence.note, kMaxNote);
  evidence.sequence = ++sequence_;
  const std::string key = evidence.key;
  entries_.insert_or_assign(key, std::move(evidence));
  if (entries_.size() <= kMaxEntries) return;
  entries_.erase(std::min_element(entries_.begin(), entries_.end(), [](const auto& a, const auto& b) {
    if (failed(a.second) != failed(b.second)) return !failed(a.second);
    return a.second.sequence < b.second.sequence;
  }));
}

void FeedbackState::invalidate(const std::string& path) {
  for (auto& [key, entry] : entries_)
    if (path.empty() || entry.path.empty() || !entry.revision.empty() || entry.path == path) entry.stale = true;
}

std::string FeedbackState::summary(const std::string& cwd) {
  if (entries_.empty()) return "";
  // Listing the workspace is only worth it while a result that depends on it still counts as fresh.
  std::string revision;
  if (std::any_of(entries_.begin(), entries_.end(), [](const auto& e) {
        return (e.second.path.empty() || !e.second.revision.empty()) && !e.second.stale;
      }))
    revision = snapshot_revision(take_snapshot(cwd));
  std::vector<const FeedbackEvidence*> ordered;
  for (auto& [key, entry] : entries_) {
    const bool moved_on = revision.empty() || entry.revision != revision;
    if (entry.path.empty()) entry.stale = entry.stale || moved_on;
    else entry.stale = entry.stale || stamp_of(entry.path) != entry.version || (!entry.revision.empty() && moved_on);
    ordered.push_back(&entry);
  }
  std::sort(ordered.begin(), ordered.end(), [](const auto* a, const auto* b) {
    return failed(*a) != failed(*b) ? failed(*a) : a->sequence > b->sequence;
  });
  std::string note =
      "[serane feedback state] Latest recorded checks. Stale results require another check; syntax checks cover only parsing.";
  size_t shown = 0;
  for (const auto* entry : ordered) {
    const std::string label = entry->path.empty()
                                  ? entry->key.substr(std::min<size_t>(8, entry->key.size()))
                                  : std::filesystem::path(entry->path).lexically_relative(cwd).string();
    const std::string line = "\n- " + visible(clip_text(label, 220)) + ": " + check_status_name(entry->status) +
                             (entry->stale ? " (stale)" : "") + "; " + clip_text(entry->note, 700);
    if (note.size() + line.size() + 80 > kSummaryBytes) break;
    note += line;
    ++shown;
  }
  if (shown < ordered.size()) note += "\n- " + std::to_string(ordered.size() - shown) + " other recorded checks omitted.";
  return note;
}

json::Value FeedbackState::save() const {
  std::vector<const FeedbackEvidence*> ordered;
  for (const auto& [key, e] : entries_) ordered.push_back(&e);
  // Oldest first, so restoring preserves eviction order.
  std::sort(ordered.begin(), ordered.end(), [](const auto* a, const auto* b) { return a->sequence < b->sequence; });
  json::Array entries;
  for (const auto* e : ordered)
    entries.emplace_back(json::Object{{"key", e->key}, {"path", e->path}, {"note", e->note},
                                      {"status", check_status_name(e->status)}, {"failure", e->last_failure}});
  return json::Value(std::move(entries));
}

void FeedbackState::restore(const json::Value& value) {
  clear();
  for (const auto& e : value.items()) {
    if (!e["key"].is_string() || !e["note"].is_string()) continue;
    FeedbackEvidence entry{e["key"].as_str(), e["path"].as_str(), e["note"].as_str(), "",
                           status_from(e["status"].as_str()), {}, true};
    entry.last_failure = e["failure"].as_str();
    record(std::move(entry));
  }
}

}  // namespace ax
