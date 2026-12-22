// Saves a project's files for undo on a thread of its own, so the model doesn't wait for it. One save at a time:
// nothing else may use the Undo until wait() has returned.
#pragma once

#include <future>
#include <optional>
#include <set>
#include <string>

#include "undo.hpp"

namespace ax {

struct SaveResult {
  bool ok = false;
  std::string error;
  std::set<std::string> changed;  // files that differ from the save before
};

class UndoQueue {
 public:
  explicit UndoQueue(Undo& undo) : undo_(undo) {}
  ~UndoQueue() { wait(); }
  UndoQueue(const UndoQueue&) = delete;
  UndoQueue& operator=(const UndoQueue&) = delete;

  void start(Undo::Mark mark);       // after wait()
  std::optional<SaveResult> wait();  // for the save started last; nothing if its result has been given already

 private:
  Undo& undo_;
  std::future<SaveResult> running_;
};

}  // namespace ax
