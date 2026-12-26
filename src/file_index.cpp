#include "file_index.hpp"

#include "workspace.hpp"

namespace ax {

FileIndex::~FileIndex() {
  stopping_ = true;
  if (thread_.joinable()) thread_.join();
}

FileIndex::Files FileIndex::files(const std::function<void()>& ready) {
  const std::lock_guard<std::mutex> lock(mu_);
  if (listing_ || std::chrono::steady_clock::now() - listed_ <= std::chrono::seconds(8)) return files_;
  listing_ = true;
  if (thread_.joinable()) thread_.join();  // it has finished: listing_ was false
  thread_ = std::thread([this, ready] {
    const Snapshot snapshot = take_snapshot(cwd_, &stopping_);
    auto names = std::make_shared<std::vector<std::string>>();
    names->reserve(snapshot.files.size());
    for (const auto& [path, stamp] : snapshot.files) names->push_back(path);
    {
      const std::lock_guard<std::mutex> done(mu_);
      files_ = std::move(names);
      listed_ = std::chrono::steady_clock::now();
      listing_ = false;
    }
    if (ready && !stopping_) ready();
  });
  return files_;
}

}  // namespace ax
