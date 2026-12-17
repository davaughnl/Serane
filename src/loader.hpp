// A value read in the background, such as a listing that would stall the interface if read on its thread.
// Thread-safe. One worker thread at most: a job asked for while another runs waits, and only the latest
// one waiting runs. `ready` is called on the worker's thread after each job.
#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace ax {

template <class T>
class Loader {
 public:
  using Value = std::shared_ptr<const T>;
  using Job = std::function<T(const std::atomic<bool>& stop)>;

  explicit Loader(std::function<void()> ready = {}) : ready_(std::move(ready)) {}
  ~Loader() {
    {
      std::lock_guard<std::mutex> g(mu_);
      stop_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
  }
  Loader(const Loader&) = delete;
  Loader& operator=(const Loader&) = delete;

  void load(Job job) {
    std::lock_guard<std::mutex> g(mu_);
    if (stop_) return;
    next_ = std::move(job);
    ++asked_;
    if (!thread_.joinable()) thread_ = std::thread([this] { work(); });
    wake_.notify_all();
  }
  // The latest result: null until the first job is done.
  Value value() const {
    std::lock_guard<std::mutex> g(mu_);
    return value_;
  }
  // Whether a job is running or waiting.
  bool busy() const {
    std::lock_guard<std::mutex> g(mu_);
    return done_ != asked_;
  }

 private:
  void work() {
    std::unique_lock<std::mutex> lk(mu_);
    for (;;) {
      wake_.wait(lk, [&] { return stop_ || next_; });
      if (stop_) return;
      Job job = std::move(next_);
      next_ = nullptr;
      const unsigned long ticket = asked_;
      lk.unlock();
      auto result = std::make_shared<const T>(job(stop_));
      lk.lock();
      if (stop_) return;
      value_ = std::move(result);
      if (!next_) done_ = ticket;
      lk.unlock();
      if (ready_) ready_();
      lk.lock();
    }
  }

  std::function<void()> ready_;
  mutable std::mutex mu_;
  std::condition_variable wake_;
  std::thread thread_;
  Job next_;
  Value value_;
  std::atomic<bool> stop_{false};
  unsigned long asked_ = 0, done_ = 0;
};

}  // namespace ax
