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

namespace {

// An inconclusive rerun doesn't resolve an earlier failure.
void carry_failure(const FeedbackEvidence& old, FeedbackEvidence& now) {
  if (!failed(old) || failed(now) || now.status == CheckStatus::Passed) return;
  now.last_failure = old.last_failure.empty() ? old.note : old.last_failure;
  now.note += "\nPrevious unresolved finding: " + now.last_failure;
  now.status = CheckStatus::Failed;
  now.stale = true;
}

// What goes first when there are too many: the oldest of those that didn't fail.
bool dropped_before(const FeedbackEvidence& a, const FeedbackEvidence& b) {
  if (failed(a) != failed(b)) return !failed(a);
  return a.sequence < b.sequence;
}

// What a summary shows first: failures, then the latest.
bool shown_before(const FeedbackEvidence* a, const FeedbackEvidence* b) {
  if (failed(*a) != failed(*b)) return failed(*a);
  return a->sequence > b->sequence;
}

bool depends_on_workspace(const FeedbackEvidence& e) { return e.path.empty() || !e.revision.empty(); }

// Marks a result stale if what it was about has changed since. `revision` is the workspace's, or "".
void expire(FeedbackEvidence& e, const std::string& revision) {
  const bool moved_on = revision.empty() || e.revision != revision;
  if (e.path.empty())
    e.stale = e.stale || moved_on;
  else
    e.stale = e.stale || stamp_of(e.path) != e.version || (!e.revision.empty() && moved_on);
}

std::string summary_line(const FeedbackEvidence& e, const std::string& cwd) {
  const std::string label = e.path.empty() ? e.key.substr(std::min<size_t>(8, e.key.size()))
                                           : std::filesystem::path(e.path).lexically_relative(cwd).string();
  return "\n- " + visible(clip_text(label, 220)) + ": " + check_status_name(e.status) + (e.stale ? " (stale)" : "") +
         "; " + clip_text(e.note, 700);
}

}  // namespace

void FeedbackState::record(FeedbackEvidence evidence) {
  if (evidence.key.empty() || evidence.key.size() > 8192) return;
  if (const auto old = entries_.find(evidence.key); old != entries_.end()) carry_failure(old->second, evidence);
  if (failed(evidence) && evidence.last_failure.empty()) evidence.last_failure = evidence.note;
  evidence.last_failure = clip_text(evidence.last_failure, 1200);
  evidence.note = clip_text(evidence.note, kMaxNote);
  evidence.sequence = ++sequence_;
  const std::string key = evidence.key;
  entries_.insert_or_assign(key, std::move(evidence));
  if (entries_.size() <= kMaxEntries) return;
  entries_.erase(std::min_element(entries_.begin(), entries_.end(),
                                  [](const auto& a, const auto& b) { return dropped_before(a.second, b.second); }));
}

void FeedbackState::invalidate(const std::string& path) {
  for (auto& [key, entry] : entries_)
    if (path.empty() || entry.path.empty() || !entry.revision.empty() || entry.path == path) entry.stale = true;
}

std::string FeedbackState::summary(const std::string& cwd) {
  if (entries_.empty()) return "";
  // Listing the workspace is only worth it while a result that depends on it still counts as fresh.
  const bool needed = std::ranges::any_of(
      entries_, [](const auto& e) { return depends_on_workspace(e.second) && !e.second.stale; });
  const std::string revision = needed ? snapshot_revision(take_snapshot(cwd)) : "";
  std::vector<const FeedbackEvidence*> ordered;
  for (auto& [key, entry] : entries_) {
    expire(entry, revision);
    ordered.push_back(&entry);
  }
  std::sort(ordered.begin(), ordered.end(), shown_before);
  std::string note =
      "[serane feedback state] Latest recorded checks. Stale results require another check; syntax checks cover only parsing.";
  size_t shown = 0;
  for (const auto* entry : ordered) {
    const std::string line = summary_line(*entry, cwd);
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
