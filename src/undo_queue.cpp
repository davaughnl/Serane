#include "undo_queue.hpp"

#include <system_error>

#include "rpc.hpp"

namespace ax {

void UndoQueue::start(Undo::Mark mark) {
  auto save = [this, mark = std::move(mark)] {
    SaveResult result;
    result.ok = undo_.save(mark, result.error, nullptr, &result.changed);
    return result;
  };
  try {
    running_ = std::async(std::launch::async, [save] {
      block_sigint();
      return save();
    });
  } catch (const std::system_error&) {  // no thread: save here, before anything changes the files
    running_ = std::async(std::launch::deferred, save);
    running_.wait();
  }
}

std::optional<SaveResult> UndoQueue::wait() {
  if (!running_.valid()) return {};
  return running_.get();
}

}  // namespace ax
