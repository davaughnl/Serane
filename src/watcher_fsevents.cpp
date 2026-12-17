// The macOS watcher: one FSEvents stream on the workspace, delivered on a private serial dispatch queue,
// so nothing polls and the CPU is idle while nothing changes.
//
// FSEvents doesn't promise that a write which has finished has reached the stream yet. drain(true) makes
// sure, as watchman does: it creates a cookie file and waits for its own event. Events arrive in order,
// so every change made before the cookie has arrived too. The cookie lives in .git/, where no editor,
// file tree or dev server looks, which is why only plain git repositories get a watcher.
#include "watcher.hpp"

#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <mutex>

namespace ax {
namespace {
constexpr size_t kMaxPending = 20000;  // beyond this a full snapshot is about as cheap: stop collecting
constexpr auto kBarrierTimeout = std::chrono::milliseconds(250);
constexpr const char* kCookie = "pikachu-sync-";

constexpr FSEventStreamEventFlags kLost = kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped |
                                          kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagRootChanged |
                                          kFSEventStreamEventFlagEventIdsWrapped | kFSEventStreamEventFlagUnmount;

class FsEventsWatcher final : public Watcher {
 public:
  ~FsEventsWatcher() override {
    if (stream_) {
      FSEventStreamStop(stream_);
      FSEventStreamInvalidate(stream_);
      FSEventStreamRelease(stream_);
    }
    // A callback already on the queue runs before this returns, so none runs once this object is gone.
    if (queue_) dispatch_sync_f(queue_, nullptr, [](void*) {});
    if (queue_) dispatch_release(queue_);
  }

  bool start(const std::string& cwd) {
    struct stat st {};
    if (lstat((cwd + "/.git").c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    struct statfs fs {};
    if (statfs(cwd.c_str(), &fs) != 0 || !(fs.f_flags & MNT_LOCAL)) return false;
    char real[PATH_MAX];
    if (!realpath(cwd.c_str(), real)) return false;
    root_ = real;  // FSEvents reports resolved paths: /private/tmp, not /tmp

    queue_ = dispatch_queue_create("pikachu.watch", DISPATCH_QUEUE_SERIAL);
    CFStringRef path = CFStringCreateWithCString(nullptr, root_.c_str(), kCFStringEncodingUTF8);
    if (!path) return false;
    CFArrayRef paths = CFArrayCreate(nullptr, reinterpret_cast<const void**>(&path), 1, &kCFTypeArrayCallBacks);
    FSEventStreamContext context{0, this, nullptr, nullptr, nullptr};
    stream_ = FSEventStreamCreate(nullptr, &FsEventsWatcher::callback, &context, paths, kFSEventStreamEventIdSinceNow, 0.0,
                                  kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer |
                                      kFSEventStreamCreateFlagWatchRoot);
    CFRelease(paths);
    CFRelease(path);
    if (!stream_) return false;
    FSEventStreamSetDispatchQueue(stream_, queue_);
    return FSEventStreamStart(stream_);
  }

  void set_listener(std::function<void(const std::string&)> listener) override {
    std::lock_guard<std::mutex> g(mu_);
    listener_ = std::move(listener);
  }

  WatchBatch drain(bool barrier) override {
    bool confirmed = true;
    if (barrier) confirmed = sync();
    std::lock_guard<std::mutex> g(mu_);
    WatchBatch out;
    out.paths.swap(paths_);
    out.complete = complete_ && confirmed;
    complete_ = true;
    return out;
  }

 private:
  static void callback(ConstFSEventStreamRef, void* info, size_t count, void* event_paths,
                       const FSEventStreamEventFlags flags[], const FSEventStreamEventId[]) {
    static_cast<FsEventsWatcher*>(info)->received(count, static_cast<char**>(event_paths), flags);
  }

  void received(size_t count, char** paths, const FSEventStreamEventFlags flags[]) {
    std::lock_guard<std::mutex> g(mu_);
    for (size_t i = 0; i < count; ++i) {
      if (flags[i] & kLost) complete_ = false;
      const std::string path = paths[i];
      if (path.size() <= root_.size() + 1 || path.compare(0, root_.size(), root_) != 0 || path[root_.size()] != '/')
        continue;  // the root itself: a change to it comes with kLost or as events for its entries
      std::string rel = path.substr(root_.size() + 1);
      if (rel.rfind(".git/", 0) == 0) {
        const std::string inside = rel.substr(5);
        if (inside.rfind(kCookie, 0) == 0) {
          cookies_.insert(inside);
          arrived_.notify_all();
          continue;
        }
        if (inside != "index" && inside != "info" && inside != "info/exclude") continue;  // git's own bookkeeping
      } else if (listener_ && rel != ".git") {
        listener_(rel);
      }
      if (paths_.size() >= kMaxPending) {
        complete_ = false;
        paths_.clear();
        continue;
      }
      if (complete_) paths_.insert(std::move(rel));  // once incomplete, the paths no longer matter
    }
  }

  // Waits until every change made before this call has been delivered. False if that couldn't be confirmed.
  bool sync() override {
    const std::string name = kCookie + std::to_string(getpid()) + "-" + std::to_string(++cookie_);
    const std::string path = root_ + "/.git/" + name;
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    close(fd);
    bool seen;
    {
      std::unique_lock<std::mutex> lk(mu_);
      seen = arrived_.wait_for(lk, kBarrierTimeout, [&] { return cookies_.contains(name); });
      cookies_.clear();
    }
    unlink(path.c_str());
    return seen;
  }

  std::string root_;
  dispatch_queue_t queue_ = nullptr;
  FSEventStreamRef stream_ = nullptr;
  std::mutex mu_;
  std::condition_variable arrived_;
  std::set<std::string> paths_, cookies_;
  std::function<void(const std::string&)> listener_;
  bool complete_ = true;
  unsigned cookie_ = 0;
};

}  // namespace

std::unique_ptr<Watcher> make_watcher(const std::string& cwd) {
  auto watcher = std::make_unique<FsEventsWatcher>();
  if (!watcher->start(cwd)) return nullptr;
  return watcher;
}

}  // namespace ax
