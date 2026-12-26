// No watcher backend here (inotify is planned for Linux), so every snapshot is a full one.
#include "watcher.hpp"

namespace ax {

std::unique_ptr<Watcher> make_watcher(const std::string&) { return nullptr; }

}  // namespace ax
