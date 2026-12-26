// The folder's files, listed in the background and kept a little while, for offering paths while the user
// types an @ mention. Thread-safe.
#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ax {

class FileIndex {
 public:
  using Files = std::shared_ptr<const std::vector<std::string>>;
  explicit FileIndex(std::string cwd) : cwd_(std::move(cwd)) {}
  ~FileIndex();
  FileIndex(const FileIndex&) = delete;
  FileIndex& operator=(const FileIndex&) = delete;

  // The files as last listed, relative to the folder: null until the first listing is done. An old listing
  // starts another, and `ready` is called (on its thread) when it's done.
  Files files(const std::function<void()>& ready);

 private:
  // These two are called with mu_ held.
  bool stale() const;
  void relist(const std::function<void()>& ready);
  // These two are called on the listing thread.
  Files list() const;
  void publish(Files files);

  std::string cwd_;
  std::mutex mu_;
  Files files_;
  std::chrono::steady_clock::time_point listed_{};
  bool listing_ = false;
  std::atomic<bool> stopping_{false};
  std::thread thread_;
};

}  // namespace ax
