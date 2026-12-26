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
#include <optional>
#include <string_view>
#include <utility>

namespace ax {
namespace {

// The server's end says this once it is listening. Anything before it is from the login files there.
constexpr std::string_view kReady = "serane-bridge:1\n";
constexpr auto kStartTime = std::chrono::seconds(30);
constexpr size_t kChunk = 32 * 1024;
constexpr size_t kMaxQueued = 1 << 20;   // towards the other end: more waits in the connections
constexpr size_t kMaxStream = 80 << 20;  // towards one connection, which is more than a request can have
constexpr size_t kMaxStreams = 64;

// The wire format: a connection's number, a type and the data's length (4, 1 and 4 bytes, the lowest first),
// then the data.
namespace frame {

enum class Type : uint8_t { Open, Data, Close };
constexpr size_t kHeader = 9;

struct Frame {
  uint32_t id;
  Type type;
  std::string_view data;
  size_t size() const { return kHeader + data.size(); }
};

void append_number(std::string& out, uint32_t n) {
  for (int shift = 0; shift < 32; shift += 8) out += static_cast<char>(n >> shift & 0xff);
}

uint32_t number(std::string_view bytes) {
  uint32_t n = 0;
  for (int i = 3; i >= 0; --i) n = n << 8 | static_cast<unsigned char>(bytes[i]);
  return n;
}

void append(std::string& out, uint32_t id, Type type, std::string_view data) {
  append_number(out, id);
  out += static_cast<char>(type);
  append_number(out, static_cast<uint32_t>(data.size()));
  out += data;
}

// The frame at the start of `in`, if all of it has arrived. `bad` is set if this is not the other end of this.
std::optional<Frame> parse(std::string_view in, bool& bad) {
  if (in.size() < kHeader) return {};
  const auto type = static_cast<uint8_t>(in[4]);
  const uint32_t length = number(in.substr(5));
  bad = type > static_cast<uint8_t>(Type::Close) || length > kChunk;
  if (bad || in.size() < kHeader + length) return {};
  return Frame{number(in), static_cast<Type>(type), in.substr(kHeader, length)};
}

}  // namespace frame

// Owns a descriptor.
class Fd {
 public:
  explicit Fd(int fd = -1) : fd_(fd) {}
  Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  Fd& operator=(Fd&&) = delete;
  ~Fd() {
    if (fd_ >= 0) close(fd_);
  }
  int get() const { return fd_; }
  explicit operator bool() const { return fd_ >= 0; }

 private:
  int fd_;
};

void nonblocking(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }
void private_fd(int fd) { fcntl(fd, F_SETFD, FD_CLOEXEC); }
bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK; }

void setup_socket(int fd) {
  private_fd(fd);
  nonblocking(fd);
#ifdef SO_NOSIGPIPE
  const int on = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
}

// A socket on which `attach` (connecting, or listening) succeeded for `path`; else an empty one.
template <class Attach>
Fd unix_socket(const std::string& path, Attach attach) {
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof address.sun_path) return Fd();
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  Fd fd(socket(AF_UNIX, SOCK_STREAM, 0));
  if (!fd || attach(fd.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) return Fd();
  setup_socket(fd.get());
  return fd;
}

// Writes what it can. False if nobody will ever read the rest.
bool drain(int fd, std::string& data) {
  size_t done = 0;
  while (done < data.size()) {
    const ssize_t n = ::write(fd, data.data() + done, data.size() - done);
    if (n > 0) done += static_cast<size_t>(n);
    else if (n < 0 && would_block()) break;
    else if (n == 0 || errno != EINTR) return false;
  }
  data.erase(0, done);
  return true;
}

struct Stream {
  Fd fd;
  std::string pending = {};  // for the connection
  bool closing = false;      // the other end has closed it: close it once that is written

  // What to wait for on it. A descriptor with nothing wanted is left out, or a closed one would report
  // that again and again.
  pollfd watch(bool may_read) const {
    short events = 0;
    if (!closing && may_read) events |= POLLIN;
    if (!pending.empty()) events |= POLLOUT;
    return {events ? fd.get() : -1, events, 0};
  }
};

// Many connections over one pair of pipes. The end with a listener opens them; the other connects each to `target`.
// Reading from the other end never waits for anything, so the two can't block each other.
class Mux {
 public:
  Mux(int in, int out, int listener, std::string target)
      : in_(in), out_(out), listener_(listener), target_(std::move(target)) {}

  // Until the other end goes away, `stop` can be read, or `watched` (if given) is deleted.
  void run(int stop, const std::string& watched) {
    enum Slot { kIn, kOut, kStop, kListener, kStreams };
    nonblocking(in_);
    nonblocking(out_);
    for (;;) {
      std::vector<pollfd> fds(kStreams);
      fds[kIn] = {in_, POLLIN, 0};
      fds[kOut] = {out_, static_cast<short>(queued_.empty() ? 0 : POLLOUT), 0};
      fds[kStop] = {stop, POLLIN, 0};
      fds[kListener] = {streams_.size() < kMaxStreams ? listener_ : -1, POLLIN, 0};
      std::vector<uint32_t> ids;
      for (const auto& [id, stream] : streams_) {
        ids.push_back(id);
        fds.push_back(stream.watch(queued_.size() < kMaxQueued));
      }
      const int ready = ::poll(fds.data(), fds.size(), watched.empty() ? -1 : 2000);
      if (ready < 0 && errno != EINTR) return;
      if (ready <= 0) {
        if (!watched.empty() && access(watched.c_str(), F_OK) != 0) return;
        continue;
      }
      if (fds[kStop].revents) return;
      if (fds[kListener].revents) accept_one();
      for (size_t i = 0; i < ids.size(); ++i)
        if (const short events = fds[kStreams + i].revents) serve(ids[i], events);
      if (fds[kIn].revents && !receive()) return;
      if (!queued_.empty() && !drain(out_, queued_)) return;
      if (fds[kOut].revents & (POLLERR | POLLNVAL)) return;
    }
  }

 private:
  void send(uint32_t id, frame::Type type, std::string_view data = {}) { frame::append(queued_, id, type, data); }

  // Closes a connection, and tells the other end if it doesn't know.
  void drop(uint32_t id, bool tell) {
    if (streams_.erase(id) && tell) send(id, frame::Type::Close);
  }

  void accept_one() {
    Fd fd(accept(listener_, nullptr, nullptr));
    if (!fd) return;
    setup_socket(fd.get());
    const uint32_t id = next_++;
    streams_.emplace(id, Stream{std::move(fd)});
    send(id, frame::Type::Open);
  }

  // The other end asks for a connection to the target.
  void open_stream(uint32_t id) {
    if (listener_ >= 0 || streams_.count(id)) return;
    Fd fd = streams_.size() < kMaxStreams ? unix_socket(target_, ::connect) : Fd();
    if (fd) streams_.emplace(id, Stream{std::move(fd)});
    else send(id, frame::Type::Close);
  }

  void serve(uint32_t id, short events) {
    Stream& stream = streams_.at(id);
    if (!stream.pending.empty() && !drain(stream.fd.get(), stream.pending)) return drop(id, !stream.closing);
    if (stream.closing) {
      if (stream.pending.empty()) drop(id, false);
      return;
    }
    if (!(events & (POLLIN | POLLHUP | POLLERR))) return;
    char buf[kChunk];
    const ssize_t n = ::read(stream.fd.get(), buf, sizeof buf);
    if (n > 0) send(id, frame::Type::Data, {buf, static_cast<size_t>(n)});
    else if (n == 0 || (!would_block() && errno != EINTR)) drop(id, true);
  }

  // Reads from the other end and acts on every complete frame. False once there is no more to come.
  bool receive() {
    char buf[kChunk * 2];
    const ssize_t n = ::read(in_, buf, sizeof buf);
    if (n < 0) return would_block() || errno == EINTR;
    if (n == 0) return false;
    input_.append(buf, static_cast<size_t>(n));
    size_t used = 0;
    bool bad = false;
    while (const auto next = frame::parse(std::string_view(input_).substr(used), bad)) {
      handle(*next);
      used += next->size();
    }
    input_.erase(0, used);
    return !bad;
  }

  void handle(const frame::Frame& message) {
    if (message.type == frame::Type::Open) return open_stream(message.id);
    const auto it = streams_.find(message.id);
    if (it == streams_.end() || it->second.closing) return;  // it was closed here meanwhile
    Stream& stream = it->second;
    if (message.type == frame::Type::Data) {
      stream.pending += message.data;
      if (!drain(stream.fd.get(), stream.pending) || stream.pending.size() > kMaxStream) drop(message.id, true);
    } else if (stream.pending.empty()) {
      drop(message.id, false);
    } else {
      stream.closing = true;
    }
  }

  int in_, out_, listener_;
  std::string target_, input_, queued_;
  std::map<uint32_t, Stream> streams_;
  uint32_t next_ = 1;
};

// The child's side of starting the server's end. Only async-signal-safe calls until it runs.
[[noreturn]] void exec_bridge(char* const* args, int input, int output) {
  setpgid(0, 0);  // Ctrl-C is for the session, which still needs this
  dup2(input, STDIN_FILENO);
  dup2(output, STDOUT_FILENO);
  if (const int null = open("/dev/null", O_WRONLY); null >= 0) dup2(null, STDERR_FILENO);
  for (const int s : {SIGINT, SIGTERM, SIGHUP, SIGPIPE}) signal(s, SIG_DFL);
  execv(args[0], args);
  _exit(127);
}

// Reads up to the ready line, one byte at a time, as what follows is the other end's first message.
bool await_ready(int fd) {
  using Clock = std::chrono::steady_clock;
  const auto deadline = Clock::now() + kStartTime;
  for (std::string said; !said.ends_with(kReady);) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    pollfd p{fd, POLLIN, 0};
    char c;
    if (left <= 0 || ::poll(&p, 1, static_cast<int>(left)) <= 0 || ::read(fd, &c, 1) != 1) return false;
    said += c;
  }
  return true;
}

// Gives the child a moment to end by itself, then kills it.
void reap(pid_t pid) {
  for (int tries = 0; tries < 20; ++tries) {
    if (waitpid(pid, nullptr, WNOHANG) != 0) return;
    usleep(25000);
  }
  kill(pid, SIGKILL);
  waitpid(pid, nullptr, 0);
}

}  // namespace

int run_relay_bridge(const std::string& path) {
  signal(SIGPIPE, SIG_IGN);
  umask(077);
  const Fd listener = unix_socket(path, [](int fd, const sockaddr* address, socklen_t size) {
    return bind(fd, address, size) != 0 ? -1 : listen(fd, 16);
  });
  if (!listener) return 1;
  if (::write(STDOUT_FILENO, kReady.data(), kReady.size()) != static_cast<ssize_t>(kReady.size())) return 1;
  Mux(STDIN_FILENO, STDOUT_FILENO, listener.get(), "").run(-1, path);
  unlink(path.c_str());
  return 0;
}

bool RelayTunnel::start(const std::vector<std::string>& argv, const std::string& relay_path, std::string& error) {
  int to[2], from[2];
  if (pipe(wake_) != 0 || pipe(to) != 0 || pipe(from) != 0) {
    error = std::strerror(errno);
    return false;
  }
  for (const int fd : {wake_[0], wake_[1], to[0], to[1], from[0], from[1]}) private_fd(fd);
  std::vector<char*> args;
  for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
  args.push_back(nullptr);
  pid_ = fork();
  if (pid_ == 0) exec_bridge(args.data(), to[0], from[1]);
  close(to[0]);
  close(from[1]);
  in_ = from[0];
  out_ = to[1];
  if (pid_ < 0) {
    error = "can't start ssh";
    return false;
  }
  if (!await_ready(in_)) {
    error = "the second session on the connection didn't start";
    return false;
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
  // The server's end stops when its input does, and ssh needs a moment to pass that on.
  if (pid_ > 0) reap(pid_);
  pid_ = -1;
}

}  // namespace ax
