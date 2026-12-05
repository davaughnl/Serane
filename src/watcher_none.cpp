// Platforms without a watcher backend yet (Linux: inotify is planned): full snapshots, as before.
#include "watcher.hpp"

namespace ax {

std::unique_ptr<Watcher> make_watcher(const std::string&) { return nullptr; }

}  // namespace ax
