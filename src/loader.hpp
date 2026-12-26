// A value read in the background, such as a listing that would stall the interface. Thread-safe. There is at
// most one worker: a job asked for while another runs waits, and only the latest one waiting runs. `ready`
// is called on the worker's thread after each job.
#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace ax {

template <class T>
class Loader {
 public:
  using Value = std::shared_ptr<const T>;
  using Job = std::function<T(const std::atomic<bool>& stop)>;

  explicit Loader(std::function<void()> ready = {}) : ready_(std::move(ready)) {}
  ~Loader() {
    {
      std::lock_guard g(mu_);
      stop_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
  }
  Loader(const Loader&) = delete;
  Loader& operator=(const Loader&) = delete;

  void load(Job job) {
    std::lock_guard g(mu_);
    if (stop_) return;
    next_ = std::move(job);
    if (!thread_.joinable()) thread_ = std::thread([this] { work(); });
    wake_.notify_all();
  }
  // The latest result: null until the first job is done.
  Value value() const {
    std::lock_guard g(mu_);
    return value_;
  }
  // Whether a job is running or waiting.
  bool busy() const {
    std::lock_guard g(mu_);
    return running_ || next_;
  }

 private:
  void work() {
    while (Job job = take()) {
      auto result = std::make_shared<const T>(job(stop_));
      if (!publish(std::move(result))) return;
      if (ready_) ready_();
    }
  }
  // Waits for the next job; an empty one means the loader is closing.
  Job take() {
    std::unique_lock lock(mu_);
    wake_.wait(lock, [&] { return stop_ || next_; });
    if (stop_) return {};
    running_ = true;
    return std::exchange(next_, nullptr);
  }
  // False if the loader closed while the job ran, which drops its result.
  bool publish(Value result) {
    std::lock_guard g(mu_);
    if (stop_) return false;
    value_ = std::move(result);
    running_ = false;
    return true;
  }

  std::function<void()> ready_;
  mutable std::mutex mu_;
  std::condition_variable wake_;
  std::thread thread_;
  Job next_;
  Value value_;
  std::atomic<bool> stop_{false};
  bool running_ = false;  // a job has been taken and its result isn't in yet
};

}  // namespace ax
