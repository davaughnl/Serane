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
constexpr const char* kCookie = "serane-sync-";

constexpr FSEventStreamEventFlags kLost = kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped |
                                          kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagRootChanged |
                                          kFSEventStreamEventFlagEventIdsWrapped | kFSEventStreamEventFlagUnmount;

// The resolved path of a workspace that can be watched: a plain git repository on a local disk. Else "".
std::string watchable_root(const std::string& cwd) {
  struct stat st {};
  if (lstat((cwd + "/.git").c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return "";
  struct statfs fs {};
  if (statfs(cwd.c_str(), &fs) != 0 || !(fs.f_flags & MNT_LOCAL)) return "";
  char real[PATH_MAX];
  if (!realpath(cwd.c_str(), real)) return "";
  return real;  // FSEvents reports resolved paths: /private/tmp, not /tmp
}

// One started FSEvents stream over a folder, with the queue its callback runs on.
class EventStream {
 public:
  EventStream() = default;
  EventStream(const EventStream&) = delete;
  EventStream& operator=(const EventStream&) = delete;

  ~EventStream() {
    if (stream_) {
      FSEventStreamStop(stream_);
      FSEventStreamInvalidate(stream_);
      FSEventStreamRelease(stream_);
    }
    if (!queue_) return;
    // A callback already on the queue runs before this returns, so none runs once this object is gone.
    dispatch_sync_f(queue_, nullptr, [](void*) {});
    dispatch_release(queue_);
  }

  bool start(const std::string& root, FSEventStreamCallback callback, void* info) {
    queue_ = dispatch_queue_create("serane.watch", DISPATCH_QUEUE_SERIAL);
    CFStringRef path = CFStringCreateWithCString(nullptr, root.c_str(), kCFStringEncodingUTF8);
    if (!path) return false;
    CFArrayRef paths = CFArrayCreate(nullptr, reinterpret_cast<const void**>(&path), 1, &kCFTypeArrayCallBacks);
    FSEventStreamContext context{0, info, nullptr, nullptr, nullptr};
    const FSEventStreamCreateFlags flags = kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer |
                                           kFSEventStreamCreateFlagWatchRoot;
    stream_ = FSEventStreamCreate(nullptr, callback, &context, paths, kFSEventStreamEventIdSinceNow, 0.0, flags);
    CFRelease(paths);
    CFRelease(path);
    if (!stream_) return false;
    FSEventStreamSetDispatchQueue(stream_, queue_);
    return FSEventStreamStart(stream_);
  }

 private:
  dispatch_queue_t queue_ = nullptr;
  FSEventStreamRef stream_ = nullptr;
};

class FsEventsWatcher final : public Watcher {
 public:
  bool start(const std::string& cwd) {
    root_ = watchable_root(cwd);
    return !root_.empty() && events_.start(root_, &FsEventsWatcher::callback, this);
  }

  void set_listener(std::function<void(const std::string&)> listener) override {
    std::lock_guard<std::mutex> g(mu_);
    listener_ = std::move(listener);
  }

  WatchBatch drain(bool barrier) override {
    const bool confirmed = !barrier || sync();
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
      changed(paths[i]);
    }
  }

  // Call with mu_ held, as for the two below.
  void changed(const std::string& path) {
    const bool below = path.size() > root_.size() + 1 && path.compare(0, root_.size(), root_) == 0 &&
                       path[root_.size()] == '/';
    if (!below) return;  // the root itself: a change to it comes with kLost or as events for its entries
    std::string rel = path.substr(root_.size() + 1);
    if (rel.rfind(".git/", 0) == 0) {
      if (!in_git(rel.substr(5))) return;
    } else if (listener_ && rel != ".git") {
      listener_(rel);
    }
    collect(std::move(rel));
  }

  // A change inside .git: true if it counts, rather than being a cookie or git's own bookkeeping.
  bool in_git(const std::string& inside) {
    if (inside.rfind(kCookie, 0) == 0) {
      cookies_.insert(inside);
      arrived_.notify_all();
      return false;
    }
    return inside == "index" || inside == "info" || inside == "info/exclude";
  }

  void collect(std::string rel) {
    if (paths_.size() >= kMaxPending) {
      complete_ = false;
      paths_.clear();
    } else if (complete_) {  // once incomplete, the paths no longer matter
      paths_.insert(std::move(rel));
    }
  }

  // Waits until every change made before this call has been delivered. False if that couldn't be confirmed.
  bool sync() override {
    const std::string name = kCookie + std::to_string(getpid()) + "-" + std::to_string(++cookie_);
    const std::string path = root_ + "/.git/" + name;
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    close(fd);
    const bool seen = wait_for_cookie(name);
    unlink(path.c_str());
    return seen;
  }

  bool wait_for_cookie(const std::string& name) {
    std::unique_lock<std::mutex> lk(mu_);
    const bool seen = arrived_.wait_for(lk, kBarrierTimeout, [&] { return cookies_.contains(name); });
    cookies_.clear();
    return seen;
  }

  std::string root_;
  std::mutex mu_;
  std::condition_variable arrived_;
  std::set<std::string> paths_, cookies_;
  std::function<void(const std::string&)> listener_;
  bool complete_ = true;
  unsigned cookie_ = 0;
  EventStream events_;  // last: stopped before what its callback uses goes
};

}  // namespace

std::unique_ptr<Watcher> make_watcher(const std::string& cwd) {
  auto watcher = std::make_unique<FsEventsWatcher>();
  if (!watcher->start(cwd)) return nullptr;
  return watcher;
}

}  // namespace ax
