#include "relay_tunnel.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <string_view>

namespace ax {

namespace {

// The server's end says this once it is listening. Anything before it is from the login files there.
constexpr std::string_view kReady = "serane-bridge:1\n";
constexpr int kStartMs = 30000;
constexpr size_t kChunk = 32 * 1024;
constexpr size_t kMaxQueued = 1 << 20;      // towards the other end: more waits in the connections
constexpr size_t kMaxStream = 80 << 20;     // towards one connection, which is more than a request can have
constexpr size_t kMaxStreams = 64;

// Each message has a connection's number, a type, and data: 4, 1 and 4 bytes, the lowest first, then the data.
enum Type : uint8_t { kOpen, kData, kClose };
constexpr size_t kHeader = 9;

void nonblocking(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }
void private_fd(int fd) { fcntl(fd, F_SETFD, FD_CLOEXEC); }

bool address_of(const std::string& path, sockaddr_un& out) {
  out = {};
  out.sun_family = AF_UNIX;
  if (path.size() >= sizeof out.sun_path) return false;
  std::memcpy(out.sun_path, path.c_str(), path.size() + 1);
  return true;
}

void setup(int fd) {
  private_fd(fd);
  nonblocking(fd);
#ifdef SO_NOSIGPIPE
  const int on = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
}

int connect_to(const std::string& path) {
  sockaddr_un to;
  if (!address_of(path, to)) return -1;
  const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  if (connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof to) != 0) return close(fd), -1;
  setup(fd);
  return fd;
}

// Writes what it can. False if nobody will ever read the rest.
bool drain(int fd, std::string& data) {
  size_t done = 0;
  while (done < data.size()) {
    const ssize_t n = ::write(fd, data.data() + done, data.size() - done);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
    if (n <= 0) return false;
    done += static_cast<size_t>(n);
  }
  data.erase(0, done);
  return true;
}

// Many connections over one pair of pipes. The end with a listener opens them; the other connects each to `target`.
// Reading from the other end never waits for anything, so the two can't block each other.
class Mux {
 public:
  Mux(int in, int out, int listener, std::string target) : in_(in), out_(out), listener_(listener), target_(std::move(target)) {}
  ~Mux() {
    for (auto& [id, s] : streams_) close(s.fd);
  }

  // Until the other end goes away, `stop` can be read, or `watched` (if given) is deleted.
  void run(int stop, const std::string& watched) {
    nonblocking(in_);
    nonblocking(out_);
    for (;;) {
      std::vector<pollfd> fds = {{in_, POLLIN, 0}, {out_, static_cast<short>(queued_.empty() ? 0 : POLLOUT), 0}, {stop, POLLIN, 0},
                                 {streams_.size() < kMaxStreams ? listener_ : -1, POLLIN, 0}};
      std::vector<uint32_t> ids;
      for (auto& [id, s] : streams_) {
        short want = 0;
        if (!s.closing && queued_.size() < kMaxQueued) want |= POLLIN;
        if (!s.data.empty()) want |= POLLOUT;
        fds.push_back({want ? s.fd : -1, want, 0});  // a closed one would otherwise report that again and again
        ids.push_back(id);
      }
      const int n = ::poll(fds.data(), fds.size(), watched.empty() ? -1 : 2000);
      if (n < 0 && errno != EINTR) return;
      if (n <= 0) {
        if (!watched.empty() && access(watched.c_str(), F_OK) != 0) return;
        continue;
      }
      if (fds[2].revents) return;
      if (fds[3].revents) accept_one();
      for (size_t i = 0; i < ids.size(); ++i)
        if (fds[i + 4].revents) serve(ids[i], fds[i + 4].revents);
      if (fds[0].revents && !receive()) return;
      if (!queued_.empty() && !drain(out_, queued_)) return;
      if (fds[1].revents & (POLLERR | POLLNVAL)) return;
    }
  }

 private:
  struct Stream {
    int fd;
    std::string data;      // for the connection
    bool closing = false;  // the other end has closed it: close it once that is written
  };

  void send(uint32_t id, Type type, std::string_view data = {}) {
    const auto number = [this](uint32_t n) { for (int i = 0; i < 4; ++i) queued_ += static_cast<char>(n >> (8 * i) & 0xff); };
    number(id);
    queued_ += static_cast<char>(type);
    number(static_cast<uint32_t>(data.size()));
    queued_ += data;
  }

  void drop(uint32_t id, bool tell) {
    const auto it = streams_.find(id);
    if (it == streams_.end()) return;
    close(it->second.fd);
    streams_.erase(it);
    if (tell) send(id, kClose);
  }

  void accept_one() {
    const int fd = accept(listener_, nullptr, nullptr);
    if (fd < 0) return;
    setup(fd);
    const uint32_t id = next_++;
    streams_.emplace(id, Stream{fd, {}, false});
    send(id, kOpen);
  }

  void serve(uint32_t id, short events) {
    Stream& s = streams_.at(id);
    if (!s.data.empty() && !drain(s.fd, s.data)) return drop(id, !s.closing);
    if (s.closing) {
      if (s.data.empty()) drop(id, false);
      return;
    }
    if (!(events & (POLLIN | POLLHUP | POLLERR))) return;
    char buf[kChunk];
    const ssize_t n = ::read(s.fd, buf, sizeof buf);
    if (n > 0) send(id, kData, {buf, static_cast<size_t>(n)});
    else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) drop(id, true);
  }

  bool receive() {
    char buf[kChunk * 2];
    const ssize_t n = ::read(in_, buf, sizeof buf);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
    if (n == 0) return false;
    input_.append(buf, static_cast<size_t>(n));
    size_t at = 0;
    while (input_.size() - at >= kHeader) {
      const auto number = [&](size_t from) {
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(static_cast<unsigned char>(input_[from + i])) << (8 * i);
        return v;
      };
      const uint32_t id = number(at), size = number(at + 5);
      const uint8_t type = static_cast<uint8_t>(input_[at + 4]);
      if (type > kClose || size > kChunk) return false;  // not the other end of this
      if (input_.size() - at < kHeader + size) break;
      handle(id, static_cast<Type>(type), std::string_view(input_).substr(at + kHeader, size));
      at += kHeader + size;
    }
    input_.erase(0, at);
    return true;
  }

  void handle(uint32_t id, Type type, std::string_view data) {
    const auto it = streams_.find(id);
    if (type == kOpen) {
      if (listener_ >= 0 || it != streams_.end()) return;
      const int fd = streams_.size() < kMaxStreams ? connect_to(target_) : -1;
      if (fd < 0) return send(id, kClose);
      streams_.emplace(id, Stream{fd, {}, false});
      return;
    }
    if (it == streams_.end() || it->second.closing) return;  // it was closed here meanwhile
    Stream& s = it->second;
    if (type == kData) {
      s.data += data;
      if (!drain(s.fd, s.data) || s.data.size() > kMaxStream) drop(id, true);
    } else if (s.data.empty()) {
      drop(id, false);
    } else {
      s.closing = true;
    }
  }

  int in_, out_, listener_;
  std::string target_, input_, queued_;
  std::map<uint32_t, Stream> streams_;
  uint32_t next_ = 1;
};

}  // namespace

int run_relay_bridge(const std::string& path) {
  signal(SIGPIPE, SIG_IGN);
  umask(077);
  sockaddr_un address;
  const int listener = socket(AF_UNIX, SOCK_STREAM, 0);
  if (listener < 0 || !address_of(path, address) || bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 ||
      listen(listener, 16) != 0)
    return 1;
  setup(listener);
  if (::write(STDOUT_FILENO, kReady.data(), kReady.size()) != static_cast<ssize_t>(kReady.size())) return 1;
  Mux(STDIN_FILENO, STDOUT_FILENO, listener, "").run(-1, path);
  unlink(path.c_str());
  return 0;
}

bool RelayTunnel::start(const std::vector<std::string>& argv, const std::string& relay_path, std::string& error) {
  int to[2], from[2];
  if (pipe(wake_) != 0 || pipe(to) != 0 || pipe(from) != 0) { error = std::strerror(errno); return false; }
  for (const int fd : {wake_[0], wake_[1], to[0], to[1], from[0], from[1]}) private_fd(fd);
  std::vector<char*> args;
  for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
  args.push_back(nullptr);
  pid_ = fork();
  if (pid_ == 0) {
    setpgid(0, 0);  // Ctrl-C is for the session, which still needs this
    dup2(to[0], STDIN_FILENO);
    dup2(from[1], STDOUT_FILENO);
    if (const int null = open("/dev/null", O_WRONLY); null >= 0) dup2(null, STDERR_FILENO);
    for (const int s : {SIGINT, SIGTERM, SIGHUP, SIGPIPE}) signal(s, SIG_DFL);
    execv(args[0], args.data());
    _exit(127);
  }
  close(to[0]), close(from[1]);
  in_ = from[0], out_ = to[1];
  if (pid_ < 0) { error = "can't start ssh"; return false; }

  // One byte at a time, as what follows is the other end's first message.
  std::string said;
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kStartMs);
  while (!said.ends_with(kReady)) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
    pollfd p{in_, POLLIN, 0};
    char c;
    if (left <= 0 || ::poll(&p, 1, static_cast<int>(left)) <= 0 || ::read(in_, &c, 1) != 1) {
      error = "the second session on the connection didn't start";
      return false;
    }
    said += c;
  }
  sigset_t all, before;  // signals go to the main thread, which waits for the session
  sigfillset(&all);
  pthread_sigmask(SIG_BLOCK, &all, &before);
  thread_ = std::thread([in = in_, out = out_, wake = wake_[0], relay_path] { Mux(in, out, -1, relay_path).run(wake, ""); });
  pthread_sigmask(SIG_SETMASK, &before, nullptr);
  return true;
}

void RelayTunnel::stop() {
  if (thread_.joinable()) {
    (void)!::write(wake_[1], "x", 1);
    thread_.join();
  }
  for (int* fd : {&in_, &out_, &wake_[0], &wake_[1]}) {
    if (*fd >= 0) close(*fd);
    *fd = -1;
  }
  if (pid_ > 0) {
    // The server's end stops when its input does. Give ssh a moment to pass that on.
    bool ended = false;
    for (int i = 0; i < 20 && !ended; ++i) {
      ended = waitpid(pid_, nullptr, WNOHANG) != 0;
      if (!ended) usleep(25000);
    }
    if (!ended) kill(pid_, SIGKILL), waitpid(pid_, nullptr, 0);
  }
  pid_ = -1;
}

}  // namespace ax
