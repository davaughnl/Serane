// The feedback layer: notes pikachu appends to tool results so the model learns
// what happened without spending turns finding out (SPEC.md, F1-F4 and "Event bus").
//   F1  after write_file / edit_file: a parse-only syntax check of that file
//   F2  around mutating calls: which workspace files were created, modified, deleted
//   F2b files the model read that changed outside its tools
// Feedback wires the parts together over an event bus: ReadLedger (reads and the write_file guard,
// which works even with notes turned off), ChangeObserver (snapshots), SyntaxChecks, FeedbackState
// (the evidence ledger) and the note budget. New sources and handlers subscribe to the bus.
// Notes are only ever appended to the current result, so history stays byte-stable.
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "change_observer.hpp"
#include "events.hpp"
#include "feedback_state.hpp"
#include "json.hpp"
#include "notes.hpp"
#include "read_ledger.hpp"
#include "syntax_checks.hpp"
#include "tools.hpp"
#include "verification.hpp"
#include "workspace.hpp"

namespace ax {

class Feedback {
 public:
  explicit Feedback(std::string cwd = "");
  // Handlers point back at this object, so it stays where it was made.
  Feedback(const Feedback&) = delete;
  Feedback& operator=(const Feedback&) = delete;
  void reset(std::string cwd);  // start afresh in cwd

  // Why this call must not run ("" if it may): a write_file that would replace
  // a file the model hasn't read all of, or that changed since. Check it before asking
  // for approval and again just before running, since approval can take a while.
  std::string refuse_write(const std::string& name, const json::Value& input) const {
    return ledger_.refuse_write(name, input);
  }

  // Call around every built-in tool execution. Without `notes`, only tracks files.
  // back_to_back: this call and the one before it are bash, and nothing else happened between them: no
  // model request, approval or other tool. Its closing snapshot can then open this one.
  void before(const std::string& name, const json::Value& input, bool notes = true, bool back_to_back = false,
              bool mutating = false, const std::atomic<bool>* cancel = nullptr);
  void after(const std::string& name, const json::Value& input, ToolResult& result,
             const std::atomic<bool>* cancel, bool notes = true, bool defer_checks = false);
  void begin_batch() { budget_.reset(); batch_checks_ = 0; batch_check_ms_ = 0; }
  // Checks these files now. Returns failures and cleared failures as notes; files that pass quietly go in passed.
  std::string check_edits(const std::vector<std::string>& paths, const std::atomic<bool>* cancel,
                          std::vector<std::string>* passed = nullptr);
  std::string flush(const std::atomic<bool>* cancel, bool consume_budget = true);
  std::string poll(const std::atomic<bool>* cancel);  // background changes since the last observation
  void verification(const std::vector<VerificationEvent>& events);
  std::string summary();
  json::Value save() const { return state_.save(); }
  void restore(const json::Value& value) { state_.restore(value); }
  // Cumulative counters, so usage records can measure feedback overhead separately.
  struct Metrics {
    int64_t elapsed_ms = 0, observation_ms = 0, checks = 0, skipped = 0, timed_out = 0;
    int64_t full_snapshots = 0, incremental_snapshots = 0, watch_fallbacks = 0;
  };
  Metrics metrics() const;
  // Bring snapshots up to date from a native file watcher where one can vouch for it (default: on).
  void set_watch(bool on) { observer_.set_watch(on); }
  // For file wakes: starts the watcher if it can run here, else says why not.
  bool ensure_watcher(std::string& why) { return observer_.ensure_watcher(why); }
  void sync_watcher() { observer_.sync_watcher(); }
  void set_path_listener(std::function<void(const std::string&)> listener) { observer_.set_path_listener(std::move(listener)); }
  EventBus& events() { return bus_; }  // for new sources and handlers

  // The last after() replaced a read_file result with "Not shown again": the caller must drop the tool's own
  // output too, if it kept that apart.
  bool repeated() const { return repeated_; }

  void clear();  // forget reads (new conversation)
  // The model can no longer see what it read (the conversation was compacted or cut back), so
  // write_file needs it read again. Changes to those files are still reported.
  void forget_content() { ledger_.forget_content(); }
  void forget_content(const std::string& abs_path) { ledger_.forget_content(abs_path); }  // just this file's

 private:
  std::string rel(const std::string& abs) const { return relative_path(cwd_, abs); }
  void subscribe();
  void changed(const std::string& path);
  void queue_check(const std::string& path);
  void add_checks(NoteSink& notes, const std::atomic<bool>* cancel, const std::set<std::string>* only = nullptr,
                  std::vector<std::string>* passed = nullptr);
  void add_changes(const std::string& name, NoteSink& notes, const std::atomic<bool>* cancel);
  void add_stale(NoteSink& notes, const std::string& path, bool is_error);

  std::string cwd_;
  EventBus bus_;
  ReadLedger ledger_;
  ChangeObserver observer_;
  SyntaxChecks checks_;
  FeedbackState state_;
  NoteBudget budget_;
  std::vector<std::string> pending_stale_;  // read files found changed before the current call
  std::set<std::string> touched_reads_;     // read files the current observation found changed
  std::map<std::string, FileStamp> pending_checks_;
  std::set<std::string> failing_;  // files whose last check failed, so the fix gets confirmed
  size_t dropped_checks_ = 0;
  size_t batch_checks_ = 0;
  long batch_check_ms_ = 0;
  bool repeated_ = false;
  Metrics metrics_;
};

}  // namespace ax
