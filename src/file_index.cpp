#include "file_index.hpp"

#include "workspace.hpp"

namespace ax {

FileIndex::~FileIndex() {
  stopping_ = true;
  if (thread_.joinable()) thread_.join();
}

FileIndex::Files FileIndex::files(const std::function<void()>& ready) {
  const std::lock_guard<std::mutex> lock(mu_);
  if (stale()) relist(ready);
  return files_;
}

bool FileIndex::stale() const {
  constexpr auto kKept = std::chrono::seconds(8);
  return !listing_ && std::chrono::steady_clock::now() - listed_ > kKept;
}

void FileIndex::relist(const std::function<void()>& ready) {
  listing_ = true;
  if (thread_.joinable()) thread_.join();  // it has finished: listing_ was false
  thread_ = std::thread([this, ready] {
    publish(list());
    if (ready && !stopping_) ready();
  });
}

FileIndex::Files FileIndex::list() const {
  const Snapshot snapshot = take_snapshot(cwd_, &stopping_);
  auto names = std::make_shared<std::vector<std::string>>();
  names->reserve(snapshot.files.size());
  for (const auto& entry : snapshot.files) names->push_back(entry.first);
  return names;
}

void FileIndex::publish(Files files) {
  const std::lock_guard<std::mutex> lock(mu_);
  files_ = std::move(files);
  listed_ = std::chrono::steady_clock::now();
  listing_ = false;
}

}  // namespace ax
