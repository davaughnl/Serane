#include "file_index.hpp"

#include "workspace.hpp"

namespace ax {

namespace {
constexpr auto kFresh = std::chrono::seconds(8);
}

FileIndex::~FileIndex() {
  stopping_ = true;
  if (thread_.joinable()) thread_.join();
}

FileIndex::Files FileIndex::files(const std::function<void()>& ready) {
  std::lock_guard<std::mutex> g(mu_);
  const auto now = std::chrono::steady_clock::now();
  if (!listing_ && now - listed_ > kFresh) {
    listing_ = true;
    if (thread_.joinable()) thread_.join();  // done: listing_ was false
    thread_ = std::thread([this, ready] {
      const Snapshot snap = take_snapshot(cwd_, &stopping_);
      auto names = std::make_shared<std::vector<std::string>>();
      names->reserve(snap.files.size());
      for (const auto& [path, stamp] : snap.files) names->push_back(path);
      {
        std::lock_guard<std::mutex> g(mu_);
        files_ = std::move(names);
        listed_ = std::chrono::steady_clock::now();
        listing_ = false;
      }
      if (ready && !stopping_) ready();
    });
  }
  return files_;
}

}  // namespace ax
