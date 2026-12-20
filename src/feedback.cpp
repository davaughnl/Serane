#include "feedback.hpp"
#include "shell_policy.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>

namespace fs = std::filesystem;
namespace ax {
namespace {
constexpr size_t kMaxListed = 20;
constexpr size_t kMaxChecks = 4;  // files per batch
constexpr long kCheckBudgetMs = 10000;
constexpr size_t kMaxPendingChecks = 128;

struct ObservationTimer {
  int64_t& elapsed;
  std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  ~ObservationTimer() {
    elapsed += std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
  }
};

std::string paths_note(const std::vector<std::string>& paths) {
  std::string out;
  size_t shown = 0;
  for (const auto& path : paths) {
    std::string item = visible(path);
    if (shown == kMaxListed || out.size() + item.size() > 2000) break;
    out += (out.empty() ? "" : ", ") + item;
    ++shown;
  }
  if (shown < paths.size()) out += ", and " + std::to_string(paths.size() - shown) + " more";
  return out;
}

NoteKind check_kind(CheckStatus status) {
  switch (status) {
    case CheckStatus::Failed: return NoteKind::CheckError;
    case CheckStatus::Passed: return NoteKind::CheckPassed;
    default: return NoteKind::CheckSkip;
  }
}

}  // namespace

// ------------------------------------------------------------ Feedback

Feedback::Feedback(std::string cwd) : cwd_(std::move(cwd)), ledger_(cwd_, bus_), observer_(cwd_, bus_) {
  subscribe();
}

void Feedback::reset(std::string cwd) {
  cwd_ = std::move(cwd);
  ledger_ = ReadLedger(cwd_, bus_);
  observer_ = ChangeObserver(cwd_, bus_);
  clear();
}

void Feedback::subscribe() {
  bus_.subscribe(EventKind::FileWritten, [this](const Event& e) { changed(e.path); });
  bus_.subscribe(EventKind::FileChanged, [this](const Event& e) {
    changed(e.path);
    if (ledger_.touched(e.path)) touched_reads_.insert(e.path);
  });
  bus_.subscribe(EventKind::FileDeleted, [this](const Event& e) {
    state_.invalidate(e.path);
    if (ledger_.touched(e.path)) touched_reads_.insert(e.path);
  });
  bus_.subscribe(EventKind::ReadStale, [this](const Event& e) { state_.invalidate(e.path); });
}

void Feedback::clear() {
  ledger_.clear();
  observer_.clear();
  state_.clear();
  checks_.clear();
  pending_checks_.clear();
  failing_.clear();
  touched_reads_.clear();
  metrics_ = {};
  dropped_checks_ = 0;
  begin_batch();
  pending_stale_.clear();
}

void Feedback::before(const std::string& name, const json::Value& input, bool notes, bool back_to_back,
                      bool mutating, const std::atomic<bool>* cancel) {
  ObservationTimer timer{metrics_.observation_ms};
  pending_stale_ = ledger_.take_stale();
  // A stale read means something did change in between: report it as that, not as this command's change.
  observer_.begin(back_to_back && pending_stale_.empty());
  bus_.begin_call(name);
  if (name == "read_file") {
    ledger_.before_read(tool_path(ToolContext{cwd_, nullptr}, name, input));
  } else if (notes && ((name == "bash" && !is_read_only_command(input["command"].as_str())) ||
                       name == "process" || mutating)) {
    observer_.open(name == "process", cancel);
  }
}

void Feedback::after(const std::string& name, const json::Value& input, ToolResult& result,
                     const std::atomic<bool>* cancel, bool with_notes, bool defer_checks) {
  ObservationTimer timer{metrics_.observation_ms};
  if (!defer_checks) begin_batch();
  NoteSink notes;
  if (with_notes) notes.add(NoteKind::Verification, result.verification);
  const std::string path = tool_path(ToolContext{cwd_, nullptr}, name, input);
  repeated_ = false;

  if (name == "read_file" && !result.is_error) {
    repeated_ = ledger_.after_read(path, result, with_notes);
  } else if ((name == "write_file" || name == "edit_file") && !result.is_error) {
    const bool was_stale = std::find(pending_stale_.begin(), pending_stale_.end(), path) != pending_stale_.end();
    if (was_stale && name == "edit_file")
      notes.add(NoteKind::StaleRead, "[pikachu] " + rel(path) +
                                         " had changed outside your tools since you read it; the edit matched the current content.");
    bus_.publish({EventKind::FileWritten, path});
    ledger_.after_write(path, name == "write_file", result.file_digest);
  } else if (!result.changes.empty()) {  // apply_patch, also what it changed before it stopped
    for (const FileChange& c : result.changes) {
      if (!c.deleted) bus_.publish({EventKind::FileWritten, c.path});
      ledger_.after_write(c.path, c.whole, c.digest);
      if (c.deleted) {
        state_.invalidate(c.path);
        observer_.mark(c.path);
      }
    }
  } else if (observer_.is_open()) {
    add_changes(name, notes, cancel);
  }

  add_stale(notes, path, result.is_error);
  if (with_notes && !defer_checks) add_checks(notes, cancel);
  bus_.end_call();
  if (!with_notes || notes.empty()) return;
  append_note(result, budget_.spend(notes, !defer_checks));
}

void Feedback::add_changes(const std::string& name, NoteSink& notes, const std::atomic<bool>* cancel) {
  touched_reads_.clear();
  const ChangeObserver::Observation seen = observer_.close(cancel);  // publishes the changes
  if (!seen.problem.empty())
    notes.add(NoteKind::TrackingProblem, "[pikachu] File changes were not tracked for this call: " + seen.problem +
                                             ". You won't be told again while this lasts, so check for changes yourself.");
  const ChangeSet& cs = seen.changes;
  if (cs.empty()) return;
  std::vector<std::string> items;
  const size_t total = cs.created.size() + cs.modified.size() + cs.deleted.size();
  auto add = [&](const std::vector<std::string>& paths, const char* verb) {
    for (const auto& p : paths) {
      std::string item = std::string(verb) + " " + p;
      if (touched_reads_.contains((fs::path(cwd_) / p).lexically_normal().string()))
        item += " (you read this earlier; re-read before editing)";
      if (items.size() < kMaxListed) items.push_back(visible(item));
    }
  };
  add(cs.modified, "modified");
  add(cs.created, "new");  // created, or no longer ignored
  add(cs.deleted, "deleted");
  touched_reads_.clear();
  std::string note = "[pikachu] " + std::to_string(total) + " file" + (total == 1 ? "" : "s") + " changed while this " +
                     (name == "bash" ? "command" : "call") + " ran" + (seen.reused ? " or just before it" : "") + ": " +
                     paths_note(items);
  if (total > items.size()) note += ", and " + std::to_string(total - items.size()) + " more";
  notes.add(NoteKind::Changes, std::move(note));
}

void Feedback::add_stale(NoteSink& notes, const std::string& path, bool is_error) {
  std::vector<std::string> stale;
  for (const auto& p : pending_stale_)
    if (p != path || is_error) stale.push_back(rel(p));
  pending_stale_.clear();
  if (!stale.empty())
    notes.add(NoteKind::StaleRead,
              "[pikachu] Changed outside your tools since you last read them: " + paths_note(stale) + ". Re-read before editing.");
}

void Feedback::queue_check(const std::string& path) {
  // Installed packages and caches aren't the model's code: checking them only crowds out its own files.
  if (in_dependency_dir(relative_path(cwd_, path))) return;
  if (pending_checks_.size() < kMaxPendingChecks || pending_checks_.contains(path)) pending_checks_[path] = stamp_of(path);
  else ++dropped_checks_;
}

void Feedback::changed(const std::string& path) {
  state_.invalidate(path);
  queue_check(path);
  observer_.mark(path);  // keep a background baseline current with known file-tool changes
}

std::string Feedback::flush(const std::atomic<bool>* cancel, bool consume_budget) {
  NoteSink notes;
  add_checks(notes, cancel);
  return consume_budget ? budget_.spend(notes, true) : notes.take(NoteBudget::kChecksAlone, NoteBudget::kBoundedSuffix);
}

std::string Feedback::check_edits(const std::vector<std::string>& paths, const std::atomic<bool>* cancel,
                                  std::vector<std::string>* passed) {
  NoteSink notes;
  const std::set<std::string> edited(paths.begin(), paths.end());
  add_checks(notes, cancel, &edited, passed);
  return budget_.spend(notes, true);
}

void Feedback::add_checks(NoteSink& notes, const std::atomic<bool>* cancel, const std::set<std::string>* only,
                          std::vector<std::string>* passed) {
  const auto start = std::chrono::steady_clock::now();
  std::string revision;
  size_t bytes = 0;
  auto spent = [&] {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
  };
  for (auto it = pending_checks_.begin(); it != pending_checks_.end() && batch_checks_ < kMaxChecks;) {
    if (only && !only->contains(it->first)) { ++it; continue; }
    const auto elapsed = batch_check_ms_ + spent();
    if (elapsed >= kCheckBudgetMs || (cancel && cancel->load())) break;
    const auto path = it->first;
    it = pending_checks_.erase(it);
    auto result = checks_.run(path, cwd_, cancel, static_cast<long>(kCheckBudgetMs - elapsed));
    ++metrics_.checks;
    metrics_.elapsed_ms += result.elapsed_ms;
    metrics_.skipped += result.status == CheckStatus::Skipped;
    metrics_.timed_out += result.status == CheckStatus::TimedOut;
    // Only failures reach the model, and the check that clears one: a passing or skipped check is noise that
    // costs tokens and invites checking by hand. The state summary still has every result.
    const bool failed = result.status == CheckStatus::Failed;
    const bool show = failed ? (failing_.insert(path), true) : result.status == CheckStatus::Passed && failing_.erase(path);
    if (result.status != CheckStatus::Skipped) ++batch_checks_;
    if (passed && result.status == CheckStatus::Passed && !show) passed->push_back(rel(path));
    if (result.workspace_dependent && revision.empty()) {
      ObservationTimer timer{metrics_.observation_ms};
      revision = snapshot_revision(observer_.current(cancel));
    }
    state_.record({"file:" + path, path, result.note, result.workspace_dependent ? revision : "", result.status, result.version});
    bus_.publish({EventKind::CheckResult, path, result.note, static_cast<int>(result.status)});
    if (show) {
      std::string text = visible(rel(path)) + ": " + result.note;
      bytes += text.size() + 1;
      notes.add(check_kind(result.status), std::move(text));
      if (bytes > NoteBudget::kCheckNotes) break;
    }
  }
  batch_check_ms_ += spent();
  if (only) return;  // report the remaining work once, at the end of the batch
  if (!pending_checks_.empty())
    notes.add(NoteKind::TrackingProblem, "[pikachu check] " + std::to_string(pending_checks_.size()) +
                                             " files still await syntax checks (batch/time budget reached); verification is incomplete.");
  if (dropped_checks_) {
    notes.add(NoteKind::TrackingProblem, "[pikachu check] Additional changed files exceeded the 128-file queue; verify the affected project explicitly.");
    dropped_checks_ = 0;
  }
}

std::string Feedback::poll(const std::atomic<bool>* cancel) {
  if (!observer_.can_observe_background()) return "";
  ObservationTimer timer{metrics_.observation_ms};
  pending_stale_ = ledger_.take_stale();
  observer_.begin(false);
  bus_.begin_call("process");
  observer_.open(true, cancel);
  NoteSink notes;
  add_changes("process", notes, cancel);
  add_stale(notes, "", false);
  bus_.end_call();
  return budget_.spend(notes, false);
}

void Feedback::verification(const std::vector<VerificationEvent>& events) {
  if (events.empty()) return;
  ObservationTimer timer{metrics_.observation_ms};
  // One snapshot is shared by all checks delivered at this observation boundary.
  const std::string revision = snapshot_revision(observer_.current(nullptr));
  for (const auto& event : events) {
    const CheckStatus status = event.no_tests ? CheckStatus::Skipped
                               : event.exit_code == 0 && !event.findings ? CheckStatus::Passed
                                                                          : CheckStatus::Failed;
    state_.record({"command:" + event.command, "", event.note, revision, status});
    bus_.publish({EventKind::Verification, "", event.command, static_cast<int>(status)});
  }
}

Feedback::Metrics Feedback::metrics() const {
  Metrics out = metrics_;
  out.full_snapshots = observer_.stats().full;
  out.incremental_snapshots = observer_.stats().incremental;
  out.watch_fallbacks = observer_.stats().fallbacks;
  return out;
}

std::string Feedback::summary() {
  ObservationTimer timer{metrics_.observation_ms};
  return state_.summary(cwd_);
}

}  // namespace ax
