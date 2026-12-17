// Feedback notes as structured items, and the byte budget they share (SPEC.md, "Event bus").
// A note keeps its kind, so when a batch is over budget the important ones are kept (a syntax error
// before a list of changed files). When everything fits, notes come out in the order they were added.
#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ax {

// In order of importance: the first is kept longest when a batch is over budget.
enum class NoteKind : uint8_t {
  CheckError,       // a syntax check found errors
  Verification,     // build or test findings
  ProcessEnded,     // a background process ended
  StaleRead,        // files the model read changed outside its tools
  TrackingProblem,  // changes couldn't be tracked
  Changes,          // files a call created, modified or deleted
  CheckPassed,      // a syntax check found nothing
  CheckSkip,        // a check couldn't run (no toolchain, unsupported type, timeout)
  Info,             // anything else: queue and budget notices
};

struct Note {
  NoteKind kind = NoteKind::Info;
  std::string text;
};

class NoteSink {
 public:
  // An empty text is ignored, and so is a key that was added before (until take() or clear()).
  void add(NoteKind kind, std::string text, const std::string& key = "");
  bool empty() const { return notes_.empty(); }
  size_t bytes() const;  // joined with "\n"
  const std::vector<Note>& notes() const { return notes_; }
  // Joined with "\n" in the order added, within `budget` bytes. Over budget, the most important notes
  // are kept (the last kept one may be cut), still in the order added, and `suffix` ends it.
  // Empties the sink.
  std::string take(size_t budget, std::string_view suffix);
  void clear();

 private:
  std::vector<Note> notes_;
  std::set<std::string> keys_;
};

// The bytes of notes the tool results of one model response may carry together.
class NoteBudget {
 public:
  static constexpr size_t kBatch = 6000;        // all notes of one batch
  static constexpr size_t kCheckReserve = 2000;  // kept back for the final syntax checks
  static constexpr size_t kCheckNotes = 4000;    // stop running checks once their notes reach this
  static constexpr size_t kChecksAlone = 5000;   // checks rendered before they are added to other notes
  static constexpr std::string_view kSuffix =
      "\n[pikachu] Further feedback omitted by the batch budget; inspect files/logs for full evidence.";
  static constexpr std::string_view kBoundedSuffix =
      "\n[pikachu] More feedback omitted; inspect the changed files and logs.";

  void reset() { remaining_ = kBatch; }
  size_t remaining() const { return remaining_; }
  // What `notes` may use now: everything left for checks, else all but the reserve.
  size_t available(bool checks) const;
  // Takes the notes within what is available and counts what they used. Empties the sink.
  std::string spend(NoteSink& notes, bool checks);

 private:
  size_t remaining_ = kBatch;
};

}  // namespace ax
