// Snapshots a project for undo on its own thread, so the model doesn't wait. One save runs at a time, and nothing
// else may touch the Undo until wait() has returned.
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
  std::set<std::string> changed;  // files that differ from the previous save
};

class UndoQueue {
 public:
  explicit UndoQueue(Undo& undo) : undo_(undo) {}
  ~UndoQueue() { wait(); }
  UndoQueue(const UndoQueue&) = delete;
  UndoQueue& operator=(const UndoQueue&) = delete;

  void start(Undo::Mark mark);       // only after wait()
  std::optional<SaveResult> wait();  // the last save's result, given once

 private:
  Undo& undo_;
  std::future<SaveResult> running_;
};

}  // namespace ax
