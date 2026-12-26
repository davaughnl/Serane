#include "feedback.hpp"
#include "shell_policy.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <utility>

namespace fs = std::filesystem;
namespace ax {
namespace {
constexpr size_t kMaxListed = 20;
constexpr size_t kMaxChecks = 4;  // files per batch
constexpr long kCheckBudgetMs = 10000;
constexpr size_t kMaxPendingChecks = 128;

using Clock = std::chrono::steady_clock;

long elapsed_ms(Clock::time_point since) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - since).count();
}

// Adds the time from its creation to its end to a total of milliseconds.
class ObservationTimer {
 public:
  explicit ObservationTimer(int64_t& total) : total_(total), start_(Clock::now()) {}
  ~ObservationTimer() { total_ += elapsed_ms(start_); }

 private:
  int64_t& total_;
  const Clock::time_point start_;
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
  if (status == CheckStatus::Failed) return NoteKind::CheckError;
  return status == CheckStatus::Passed ? NoteKind::CheckPassed : NoteKind::CheckSkip;
}

CheckStatus verification_status(const VerificationEvent& event) {
  if (event.no_tests) return CheckStatus::Skipped;
  return event.exit_code == 0 && !event.findings ? CheckStatus::Passed : CheckStatus::Failed;
}

// Whether a bash command or another call could change files, so its effects are worth a snapshot.
bool may_change_files(const std::string& name, const json::Value& input, bool mutating) {
  if (name == "bash") return mutating || !is_read_only_command(input["command"].as_str());
  return mutating || name == "process";
}

bool contains_path(const std::vector<std::string>& paths, const std::string& path) {
  return std::find(paths.begin(), paths.end(), path) != paths.end();
}

// The first files of a change set, each with what happened to it.
class ChangeList {
 public:
  ChangeList(const std::string& cwd, const std::set<std::string>& read_before) : cwd_(cwd), read_before_(read_before) {}

  void add(const std::vector<std::string>& paths, std::string_view verb) {
    total_ += paths.size();
    for (const auto& path : paths) {
      if (items_.size() >= kMaxListed) break;
      items_.push_back(visible(line(path, verb)));
    }
  }

  std::string note(const std::string& name, bool reused) const {
    std::string out = "[serane] " + std::to_string(total_) + (total_ == 1 ? " file" : " files") + " changed while this ";
    out += name == "bash" ? "command" : "call";
    out += reused ? " ran or just before it: " : " ran: ";
    out += paths_note(items_);
    if (total_ > items_.size()) out += ", and " + std::to_string(total_ - items_.size()) + " more";
    return out;
  }

 private:
  std::string line(const std::string& path, std::string_view verb) const {
    std::string out = std::string(verb) + " " + path;
    if (read_before_.contains((fs::path(cwd_) / path).lexically_normal().string()))
      out += " (you read this earlier; re-read before editing)";
    return out;
  }

  const std::string& cwd_;
  const std::set<std::string>& read_before_;
  std::vector<std::string> items_;  // at most kMaxListed
  size_t total_ = 0;
};

}  // namespace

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
  // A file the model had read, and that has now changed, is pointed out in the next change note.
  const auto remember_read = [this](const std::string& path) {
    if (ledger_.touched(path)) touched_reads_.insert(path);
  };
  const auto stale = [this](const Event& e) { state_.invalidate(e.path); };
  bus_.subscribe(EventKind::FileWritten, [this](const Event& e) { changed(e.path); });
  bus_.subscribe(EventKind::FileChanged, [this, remember_read](const Event& e) {
    changed(e.path);
    remember_read(e.path);
  });
  bus_.subscribe(EventKind::FileDeleted, [stale, remember_read](const Event& e) {
    stale(e);
    remember_read(e.path);
  });
  bus_.subscribe(EventKind::ReadStale, stale);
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
  if (name == "read_file")
    ledger_.before_read(tool_path(ToolContext{cwd_, nullptr}, name, input));
  else if (notes && may_change_files(name, input, mutating))
    observer_.open(name == "process", cancel);
}

void Feedback::after(const std::string& name, const json::Value& input, ToolResult& result,
                     const std::atomic<bool>* cancel, bool with_notes, bool defer_checks) {
  ObservationTimer timer{metrics_.observation_ms};
  if (!defer_checks) begin_batch();
  NoteSink notes;
  if (with_notes) notes.add(NoteKind::Verification, result.verification);
  const std::string path = tool_path(ToolContext{cwd_, nullptr}, name, input);
  repeated_ = false;

  const bool reading = name == "read_file", editing = name == "edit_file";
  const bool writing = editing || name == "write_file";
  if (reading && !result.is_error) {
    repeated_ = ledger_.after_read(path, result, with_notes);
  } else if (writing && !result.is_error) {
    if (editing && contains_path(pending_stale_, path))
      notes.add(NoteKind::StaleRead, "[serane] " + rel(path) +
                                         " had changed outside your tools since you read it; the edit matched the current content.");
    bus_.publish({EventKind::FileWritten, path});
    ledger_.after_write(path, !editing, result.file_digest);
  } else if (!result.changes.empty()) {  // apply_patch, also what it changed before it stopped
    for (const FileChange& c : result.changes) {
      if (!c.deleted) bus_.publish({EventKind::FileWritten, c.path});
      ledger_.after_write(c.path, c.whole, c.digest);
      if (!c.deleted) continue;
      state_.invalidate(c.path);
      observer_.mark(c.path);
    }
  } else if (observer_.is_open()) {
    add_changes(name, notes, cancel);
  }

  add_stale(notes, path, result.is_error);
  if (with_notes && !defer_checks) add_checks(notes, cancel);
  bus_.end_call();
  if (with_notes && !notes.empty()) append_note(result, budget_.spend(notes, !defer_checks));
}

void Feedback::add_changes(const std::string& name, NoteSink& notes, const std::atomic<bool>* cancel) {
  touched_reads_.clear();
  const ChangeObserver::Observation seen = observer_.close(cancel);  // publishes the changes
  if (!seen.problem.empty())
    notes.add(NoteKind::TrackingProblem, "[serane] File changes were not tracked for this call: " + seen.problem +
                                             ". You won't be told again while this lasts, so check for changes yourself.");
  const ChangeSet& cs = seen.changes;
  if (cs.empty()) return;
  ChangeList list(cwd_, touched_reads_);
  list.add(cs.modified, "modified");
  list.add(cs.created, "new");  // created, or no longer ignored
  list.add(cs.deleted, "deleted");
  touched_reads_.clear();
  notes.add(NoteKind::Changes, list.note(name, seen.reused));
}

void Feedback::add_stale(NoteSink& notes, const std::string& path, bool is_error) {
  std::vector<std::string> stale;
  for (const auto& p : pending_stale_)
    if (p != path || is_error) stale.push_back(rel(p));
  pending_stale_.clear();
  if (!stale.empty())
    notes.add(NoteKind::StaleRead,
              "[serane] Changed outside your tools since you last read them: " + paths_note(stale) + ". Re-read before editing.");
}

void Feedback::queue_check(const std::string& path) {
  // Installed packages and caches aren't the model's code: checking them only crowds out its own files.
  if (in_dependency_dir(relative_path(cwd_, path))) return;
  if (!pending_checks_.contains(path) && pending_checks_.size() >= kMaxPendingChecks) {
    ++dropped_checks_;
    return;
  }
  pending_checks_[path] = stamp_of(path);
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
  const auto start = Clock::now();
  std::string revision;
  size_t bytes = 0;
  auto next = pending_checks_.begin();
  while (next != pending_checks_.end() && batch_checks_ < kMaxChecks) {
    if (only && !only->contains(next->first)) {
      ++next;
      continue;
    }
    const long left = kCheckBudgetMs - (batch_check_ms_ + elapsed_ms(start));
    if (left <= 0 || (cancel && cancel->load())) break;
    const std::string path = next->first;
    next = pending_checks_.erase(next);

    const auto result = checks_.run(path, cwd_, cancel, left);
    ++metrics_.checks;
    metrics_.elapsed_ms += result.elapsed_ms;
    metrics_.skipped += result.status == CheckStatus::Skipped;
    metrics_.timed_out += result.status == CheckStatus::TimedOut;
    if (result.status != CheckStatus::Skipped) ++batch_checks_;

    // Only failures reach the model, and the check that clears one: a passing or skipped check is noise that
    // costs tokens and invites checking by hand. The state summary still has every result.
    bool show = false;
    if (result.status == CheckStatus::Failed) {
      failing_.insert(path);
      show = true;
    } else if (result.status == CheckStatus::Passed) {
      show = failing_.erase(path) > 0;
      if (!show && passed) passed->push_back(rel(path));
    }

    if (result.workspace_dependent && revision.empty()) {
      ObservationTimer timer{metrics_.observation_ms};
      revision = snapshot_revision(observer_.current(cancel));
    }
    state_.record({"file:" + path, path, result.note, result.workspace_dependent ? revision : "", result.status, result.version});
    bus_.publish({EventKind::CheckResult, path, result.note, static_cast<int>(result.status)});
    if (!show) continue;
    std::string text = visible(rel(path)) + ": " + result.note;
    bytes += text.size() + 1;
    notes.add(check_kind(result.status), std::move(text));
    if (bytes > NoteBudget::kCheckNotes) break;
  }
  batch_check_ms_ += elapsed_ms(start);
  if (only) return;  // report the remaining work once, at the end of the batch
  const auto incomplete = [&](const std::string& what) { notes.add(NoteKind::TrackingProblem, "[serane check] " + what); };
  if (!pending_checks_.empty())
    incomplete(std::to_string(pending_checks_.size()) +
               " files still await syntax checks (batch/time budget reached); verification is incomplete.");
  if (std::exchange(dropped_checks_, 0))
    incomplete("Additional changed files exceeded the 128-file queue; verify the affected project explicitly.");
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
    const CheckStatus status = verification_status(event);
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
