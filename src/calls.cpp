#include "calls.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <system_error>
#include <vector>

namespace ax {

using json::Object;
using json::Value;

namespace {

constexpr int kVersion = 1;
constexpr size_t kMaxRequest = 16 << 20;
constexpr size_t kMaxClients = 64;
constexpr int kSendSeconds = 10;

bool set_flags(int fd, bool nonblocking) {
  const int flags = fcntl(fd, F_GETFL);
  return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && flags >= 0 &&
         fcntl(fd, F_SETFL, nonblocking ? flags | O_NONBLOCK : flags & ~O_NONBLOCK) == 0;
}

// An address for `path`, or false if it's too long.
bool socket_address(const std::string& path, sockaddr_un& out) {
  out = {};
  out.sun_family = AF_UNIX;
  if (path.empty() || path.size() >= sizeof out.sun_path) return false;
  std::memcpy(out.sun_path, path.c_str(), path.size() + 1);
  return true;
}

bool same_user(int fd) {
#if defined(__linux__)
  ucred cred{};
  socklen_t size = sizeof cred;
  return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &size) == 0 && cred.uid == geteuid();
#else
  uid_t uid = 0;
  gid_t gid = 0;
  return getpeereid(fd, &uid, &gid) == 0 && uid == geteuid();
#endif
}

// Takes the same time however much of it is right.
bool same_key(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); ++i) diff = static_cast<unsigned char>(diff | (a[i] ^ b[i]));
  return diff == 0;
}

bool send_all(int fd, const std::string& data) {
  for (size_t done = 0; done < data.size();) {
    const ssize_t n = write(fd, data.data() + done, data.size() - done);
    if (n > 0) done += static_cast<size_t>(n);
    else if (n == 0 || errno != EINTR) return false;
  }
  return true;
}

// Answers a call and hangs up.
void answer(int fd, const Value& reply) {
  timeval limit{kSendSeconds, 0};
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
  if (set_flags(fd, false)) send_all(fd, reply.dump() + "\n");
  close(fd);
}

Value not_run(const char* why) {
  return Value(Object{{"exit", static_cast<int>(kCallNotRun)}, {"err", std::string("Not run: ") + why}});
}

constexpr const char* kStopped = "pikachu has stopped waiting for this command, so it can't call MCP tools any more.";

}  // namespace

// --- In pikachu

std::unique_ptr<CallServer> CallServer::start(const std::string& dir, std::function<void()> notify) {
  std::unique_ptr<CallServer> s(new CallServer);
  std::random_device rnd;
  char buf[40];
  std::snprintf(buf, sizeof buf, "%08x%08x%08x%08x", rnd(), rnd(), rnd(), rnd());
  s->key_ = buf;
  std::snprintf(buf, sizeof buf, "/calls-%08x", rnd());
  const std::string path = dir + buf;
  sockaddr_un addr{};
  if (dir.empty() || !socket_address(path, addr)) return nullptr;
  s->listen_ = socket(AF_UNIX, SOCK_STREAM, 0);
  if (s->listen_ < 0 || !set_flags(s->listen_, true) ||
      bind(s->listen_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0)
    return nullptr;
  s->path_ = path;  // from here on it has to be removed
  if (chmod(path.c_str(), 0600) != 0 || listen(s->listen_, 64) != 0 || !make_pipe(s->wake_)) return nullptr;
  s->notify_ = std::move(notify);
  try {
    s->thread_ = std::thread([raw = s.get()] { raw->run(); });
  } catch (const std::system_error&) {
    return nullptr;
  }
  return s;
}

CallServer::~CallServer() {
  if (!path_.empty()) unlink(path_.c_str());
  if (thread_.joinable()) {
    close(wake_[1]);
    wake_[1] = -1;
    thread_.join();
  }
  if (listen_ >= 0) close(listen_);
  for (int fd : wake_)
    if (fd >= 0) close(fd);
  for (const Call& c : calls_) answer(c.fd, not_run(kStopped));
}

bool CallServer::waiting() const {
  std::lock_guard<std::mutex> g(mu_);
  return !calls_.empty();
}

void CallServer::handle_next(const Handler& handler, const std::atomic<bool>* cancel) {
  Call call{};
  {
    std::lock_guard<std::mutex> g(mu_);
    if (calls_.empty()) return;
    call = std::move(calls_.front());
    calls_.pop_front();
  }
  // It sends nothing after its request, so if there is something to read, it has gone.
  pollfd p{call.fd, POLLIN, 0};
  if (poll(&p, 1, 0) != 0) {
    close(call.fd);
    return;
  }
  const Value reply = handler(call.request);
  if (!cancel || !cancel->load()) return answer(call.fd, reply);
  std::lock_guard<std::mutex> g(mu_);
  calls_.push_front(std::move(call));
}

// Reads requests, and leaves them for handle_next().
void CallServer::run() {
  block_sigint();
  struct Client {
    int fd;
    std::string data;
  };
  std::vector<Client> clients;
  std::vector<pollfd> fds;
  char buf[65536];
  for (;;) {
    fds = {{wake_[0], POLLIN, 0}, {clients.size() < kMaxClients ? listen_ : -1, POLLIN, 0}};
    for (const Client& c : clients) fds.push_back({c.fd, POLLIN, 0});
    if (poll(fds.data(), static_cast<nfds_t>(fds.size()), -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (fds[0].revents) break;

    std::vector<Client> left;
    for (size_t i = 0; i < clients.size(); ++i) {
      Client& c = clients[i];
      if (!fds[i + 2].revents) {
        left.push_back(std::move(c));
        continue;
      }
      const ssize_t n = read(c.fd, buf, sizeof buf);
      if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
        left.push_back(std::move(c));
        continue;
      }
      if (n > 0) c.data.append(buf, static_cast<size_t>(n));
      if (n <= 0 || c.data.size() > kMaxRequest) {
        close(c.fd);
      } else if (c.data.back() != '\n') {
        left.push_back(std::move(c));
      } else {
        Value request;
        if (!json::try_parse(c.data, request) || !same_key(request["key"].as_str(), key_)) {
          answer(c.fd, not_run("this isn't the command that pikachu is waiting for."));
        } else if (request["version"].as_num() != kVersion) {
          answer(c.fd, not_run("it was sent by a different version of pikachu. Use \"$PIKACHU_BIN\"."));
        } else {
          used_ = true;
          {
            std::lock_guard<std::mutex> g(mu_);
            calls_.push_back({c.fd, std::move(request)});
          }
          notify_();
        }
      }
    }
    clients = std::move(left);

    if (fds[1].revents) {
      const int fd = accept(listen_, nullptr, nullptr);
      if (fd >= 0 && same_user(fd) && set_flags(fd, true)) clients.push_back({fd, ""});
      else if (fd >= 0) close(fd);
      else if (errno == EMFILE || errno == ENFILE) usleep(10000);
    }
  }
  for (const Client& c : clients) answer(c.fd, not_run(kStopped));
}

std::string mcp_data(const Value& result, std::string& left_out) {
  left_out.clear();
  std::string text;
  size_t others = 0;
  bool first = true;
  for (const Value& c : result["content"].items()) {
    const Value* t = c["type"].as_str() == "text" ? c.find("text") : c["type"].as_str() == "resource" ? c["resource"].find("text") : nullptr;
    if (!t || !t->is_string()) {
      ++others;
      continue;
    }
    if (!first) text += "\n";
    first = false;
    text += t->as_str();
  }
  if (others) left_out = std::to_string(others) + (others == 1 ? " part that isn't text was" : " parts that aren't text were") + " left out; --raw has everything";
  return result["structuredContent"].is_null() ? text : result["structuredContent"].dump();
}

// --- In the command

int run_mcp_call(int argc, char** argv) {
  signal(SIGPIPE, SIG_IGN);
  auto fail = [](int code, const std::string& why) {
    std::fprintf(stderr, "pikachu mcp call: %s\n", why.c_str());
    return code;
  };
  const char* usage = "use: pikachu mcp call <tool> [<input as JSON>, or - to read it from stdin] [--raw]";
  std::vector<std::string> args;
  bool raw = false;
  for (int i = 0; i < argc; ++i) {
    if (std::string(argv[i]) == "--raw") raw = true;
    else args.push_back(argv[i]);
  }
  if (args.empty() || args.size() > 2) return fail(kCallUsage, usage);

  Value input(Object{});
  if (args.size() == 2) {
    std::string text = args[1], error;
    if (text == "-") {
      text.clear();
      char buf[65536];
      ssize_t n = 0;
      while (text.size() <= kMaxRequest && ((n = read(STDIN_FILENO, buf, sizeof buf)) > 0 || (n < 0 && errno == EINTR)))
        if (n > 0) text.append(buf, static_cast<size_t>(n));
      if (n < 0) return fail(kCallUsage, std::string("can't read stdin: ") + std::strerror(errno));
    }
    if (!json::try_parse(text, input, &error)) return fail(kCallUsage, "the input isn't valid JSON (" + error + "); " + usage);
    if (!input.is_object()) return fail(kCallUsage, std::string("the input must be a JSON object; ") + usage);
  }

  const char* where = std::getenv("PIKACHU_CALLS");
  const std::string to = where ? where : "";
  const size_t colon = to.rfind(':');
  if (to == kNoCalls)
    return fail(kCallNotRun, "Not run: pikachu couldn't set this up. If TMPDIR is a long path, start pikachu with a shorter one.");
  if (colon == std::string::npos)
    return fail(kCallNotRun, "Not run: this only works in a command that pikachu is running, without tty, if it has MCP servers.");
  const std::string request = Value(Object{{"version", kVersion}, {"key", to.substr(colon + 1)}, {"tool", args[0]},
                                           {"input", std::move(input)}, {"raw", raw}}).dump() + "\n";
  if (request.size() > kMaxRequest) return fail(kCallUsage, "the input is too large");
  sockaddr_un addr{};
  const int fd = socket_address(to.substr(0, colon), addr) ? socket(AF_UNIX, SOCK_STREAM, 0) : -1;
  if (fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 || connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
      !send_all(fd, request))  // it isn't used without the newline at its end
    return fail(kCallNotRun, std::string("Not run: ") + kStopped);

  std::string data;
  char buf[65536];
  for (ssize_t n; (n = read(fd, buf, sizeof buf)) > 0 || (n < 0 && errno == EINTR);)
    if (n > 0) data.append(buf, static_cast<size_t>(n));
  Value reply;
  if (data.empty() || data.back() != '\n' || !json::try_parse(data, reply) || !reply["exit"].is_number())
    return fail(kCallUnknown, "pikachu didn't answer, so the tool may or may not have run. Check before calling it again.");

  std::string out = reply["out"].as_str();
  if (!out.empty() && out.back() != '\n') out += "\n";
  const bool written = std::fwrite(out.data(), 1, out.size(), stdout) == out.size() && std::fflush(stdout) == 0;
  if (!reply["err"].as_str().empty()) std::fprintf(stderr, "%s\n", reply["err"].as_str().c_str());
  const int code = static_cast<int>(reply["exit"].as_num());
  return code == kCallOk && !written ? fail(kCallFailed, "the tool ran, but its result couldn't be written") : code;
}

}  // namespace ax
