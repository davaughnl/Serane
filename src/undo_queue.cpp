#include "undo_queue.hpp"

#include <system_error>

#include "rpc.hpp"

namespace ax {

void UndoQueue::start(Undo::Mark mark) {
  auto save = [this, mark = std::move(mark)] {
    SaveResult r;
    r.ok = undo_.save(mark, r.error, nullptr, &r.changed);
    return r;
  };
  try {
    running_ = std::async(std::launch::async, [save] {
      block_sigint();
      return save();
    });
  } catch (const std::system_error&) {  // no thread to be had: do it now
    std::promise<SaveResult> done;
    done.set_value(save());
    running_ = done.get_future();
  }
}

std::optional<SaveResult> UndoQueue::wait() {
  if (!running_.valid()) return {};
  return running_.get();
}

}  // namespace ax
