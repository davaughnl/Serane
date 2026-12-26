#include "relay.hpp"

#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <fcntl.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <list>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "agent.hpp"
#include "http.hpp"
#include "json.hpp"
#include "provider.hpp"
#include "util.hpp"
#include "web.hpp"

namespace ax {

using json::Object;
using json::Value;

namespace {

constexpr size_t kMaxHead = 64 * 1024;
constexpr size_t kMaxBody = 64 << 20;  // more than any provider takes
constexpr size_t kMaxConnections = 32;
constexpr long kListTimeoutMs = 30000;
constexpr long kWebTimeoutMs = 90000;

struct Request {
  std::string method, path, body;
  std::vector<std::pair<std::string, std::string>> headers;  // names in lower case

  std::string header(std::string_view name) const {
    const auto found = std::ranges::find(headers, name, [](const auto& h) -> const std::string& { return h.first; });
    return found == headers.end() ? "" : found->second;
  }
};

// The request line and the headers, each ending in CRLF. Nothing in them is trusted.
bool parse_head(std::string_view head, Request& out) {
  auto next_line = [&head] {
    const size_t end = head.find("\r\n");
    const std::string_view line = head.substr(0, end);
    head.remove_prefix(end + 2);
    return line;
  };
  const std::string_view first = next_line();
  const size_t method_end = first.find(' ');
  if (method_end == first.npos) return false;
  const size_t path_end = first.find(' ', method_end + 1);
  if (path_end == first.npos) return false;
  out.method = first.substr(0, method_end);
  out.path = first.substr(method_end + 1, path_end - method_end - 1);
  while (!head.empty()) {
    const std::string_view line = next_line();
    const size_t colon = line.find(':');
    if (colon == line.npos) return false;
    const std::string_view value = line.substr(std::min(line.find_first_not_of(" \t", colon + 1), line.size()));
    // A bare CR, LF or NUL could smuggle in another header when the value is passed on.
    if (value.find_first_of(std::string_view("\r\n\0", 3)) != value.npos) return false;
    out.headers.emplace_back(lowered(line.substr(0, colon)), value);
  }
  return true;
}

// The length of the body to expect. Chunked requests aren't something HttpClient sends.
bool body_length(const Request& request, size_t& length) {
  length = 0;
  if (!request.header("transfer-encoding").empty()) return false;
  const std::string text = request.header("content-length");
  if (text.empty()) return true;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), length);
  return error == std::errc() && end == text.data() + text.size() && length <= kMaxBody;
}

// The connection from the server.
class Peer {
 public:
  explicit Peer(int fd) : fd_(fd) {}
  int fd() const { return fd_; }

  // False when the connection is over, or isn't speaking HTTP the way HttpClient does.
  bool read(Request& out) {
    out = {};
    size_t end;
    while ((end = in_.find("\r\n\r\n")) == std::string::npos)
      if (in_.size() > kMaxHead || !fill()) return false;
    if (end > kMaxHead || !parse_head(std::string_view(in_).substr(0, end + 2), out)) return false;
    in_.erase(0, end + 4);
    size_t length;
    if (!body_length(out, length)) return false;
    while (in_.size() < length)
      if (!fill()) return false;
    out.body = in_.substr(0, length);
    in_.erase(0, length);
    return true;
  }

  bool send(std::string_view data) {
    while (!data.empty()) {
      const ssize_t n = ::send(fd_, data.data(), data.size(), 0);
      if (n > 0) data.remove_prefix(static_cast<size_t>(n));
      else if (n == 0 || errno != EINTR) return false;
    }
    return true;
  }

  bool reply(long status, std::string_view body, double retry_after = -1) {
    std::string head = "HTTP/1.1 " + std::to_string(status) + " Relayed\r\ncontent-type: application/json\r\ncontent-length: " +
                       std::to_string(body.size()) + "\r\n";
    if (retry_after >= 0) head += "retry-after: " + std::to_string(static_cast<long>(retry_after + 0.999)) + "\r\n";
    return send(head + "\r\n") && send(body);
  }

  bool refuse(long status, const std::string& why) {
    return reply(status, Value(Object{{"error", Value(Object{{"type", "relay"}, {"message", why}})}}).dump());
  }

  bool unreachable(const std::string& error) { return refuse(502, "your computer couldn't reach the provider: " + error); }

 private:
  bool fill() {
    char buf[65536];
    ssize_t n;
    do n = ::recv(fd_, buf, sizeof buf, 0);
    while (n < 0 && errno == EINTR);
    if (n > 0) in_.append(buf, static_cast<size_t>(n));
    return n > 0;
  }

  int fd_;
  std::string in_;
};

// Sets `gone` when the server hangs up during a request, as it does when the user presses Ctrl-C there, so the
// provider's reply is stopped too.
class HangupWatch {
 public:
  HangupWatch(int fd, std::atomic<bool>& gone) {
    if (pipe(wake_) != 0) {
      wake_[0] = wake_[1] = -1;
      return;
    }
    for (const int end : wake_) fcntl(end, F_SETFD, FD_CLOEXEC);
    thread_ = std::thread([fd, wake = wake_[0], &gone] { watch(fd, wake, gone); });
  }
  ~HangupWatch() {
    if (wake_[1] >= 0) close(wake_[1]);  // wakes the thread
    if (thread_.joinable()) thread_.join();
    if (wake_[0] >= 0) close(wake_[0]);
  }

 private:
  static void watch(int fd, int wake, std::atomic<bool>& gone) {
    pollfd fds[2] = {{fd, POLLIN, 0}, {wake, POLLIN, 0}};
    while (::poll(fds, 2, -1) < 0)
      if (errno != EINTR) return;
    char c;
    if (!fds[1].revents && fds[0].revents && ::recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT) <= 0) gone = true;
  }

  int wake_[2];
  std::thread thread_;
};

// The provider's stream on its way back to the server, as a chunked reply that begins with the first data.
class ChunkedReply {
 public:
  ChunkedReply(Peer& peer, std::atomic<bool>& gone) : peer_(peer), gone_(gone) {}
  bool started() const { return started_; }

  void write(std::string_view data) {
    if (data.empty() || gone_) return;
    if (!started_) send("HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\ntransfer-encoding: chunked\r\n\r\n");
    started_ = true;
    char size[24];
    std::snprintf(size, sizeof size, "%zx\r\n", data.size());
    send(size);
    send(data);
    send("\r\n");
  }

  bool finish() { return peer_.send("0\r\n\r\n"); }

 private:
  void send(std::string_view part) {
    if (!gone_ && !peer_.send(part)) gone_ = true;
  }

  Peer& peer_;
  std::atomic<bool>& gone_;
  bool started_ = false;
};

// What the serane on the server may say to the provider. Everything else about the request is decided here.
bool passed_on(std::string_view header) {
  static constexpr std::string_view kAllowed[] = {"content-type",    "accept",     "anthropic-version",
                                                  "anthropic-beta",  "session-id", "x-client-request-id",
                                                  "x-codex-exclude", "x-opencode-session", "x-session-affinity"};
  return std::ranges::find(kAllowed, header) != std::end(kAllowed);
}

enum class Route { Model, Models, Web, None };

Route route_of(const Request& request, Api api) {
  if (request.method == "GET") return request.path == "/models" ? Route::Models : Route::None;
  if (request.method != "POST") return Route::None;
  if (request.path == "/web") return Route::Web;
  return request.path == "/model" + std::string(request_path(api)) ? Route::Model : Route::None;
}

}  // namespace

const std::string& relay_socket() {
  static const std::string path = env_value("SERANE_RELAY");
  return path;
}

std::string relay_provider() { return env_value("SERANE_RELAY_PROVIDER"); }

struct Relay::State {
  struct Connection {
    int fd;
    std::atomic<bool> done{false};
    std::thread thread;
  };

  Config cfg;
  int max_requests;
  int listener = -1;
  std::string path;
  std::atomic<bool> stopping{false};
  std::atomic<int> used{0}, model{0};
  std::thread accepting;
  std::mutex mu;  // for connections and their fds
  std::list<Connection> connections;

  // The handlers below return false when the connection can't be used again.

  // Sends a request on and streams the reply back. With `rejected`, a 401 is left unanswered and reported there,
  // so that the caller can try again.
  bool forward(Peer& peer, HttpClient& http, const std::string& url, const std::vector<std::string>& headers,
               const std::string& body, long timeout_ms, bool* rejected = nullptr) {
    std::atomic<bool> gone{false};
    ChunkedReply reply(peer, gone);
    HangupWatch watch(peer.fd(), gone);
    const HttpResult result = http.post_stream(
        url, headers, body, [&reply](std::string_view data) { reply.write(data); }, gone, timeout_ms, &stopping);
    if (gone || stopping || result.aborted) return false;
    // Hanging up without the last chunk says the reply is incomplete.
    if (reply.started()) return result.error.empty() && reply.finish();
    if (!result.error.empty()) return peer.unreachable(result.error);
    if (result.status == 401 && rejected) {
      *rejected = true;
      return true;
    }
    return peer.reply(result.status, result.error_body, result.retry_after);
  }

  bool serve_model(const Request& request, Peer& peer, HttpClient& http) {
    ++model;
    std::vector<std::string> plain;
    for (const auto& [name, value] : request.headers)
      if (passed_on(name)) plain.push_back(name + ": " + value);
    plain.insert(plain.end(), cfg.provider_headers.begin(), cfg.provider_headers.end());
    const std::string url = cfg.base_url + std::string(request_path(cfg.api));
    std::string rejected_token;
    for (;;) {
      std::vector<std::string> headers = plain;
      std::string token, error;
      if (!add_credentials(cfg, rejected_token, headers, token, error)) return peer.refuse(403, error);
      bool rejected = false;
      const bool may_retry = cfg.get_token && rejected_token.empty();
      const bool usable = forward(peer, http, url, headers, request.body, 0, may_retry ? &rejected : nullptr);
      if (!rejected) return usable;
      rejected_token = token;  // get another one, once
    }
  }

  bool serve_models(Peer& peer, HttpClient& http) {
    std::vector<std::string> headers = cfg.provider_headers;
    if (cfg.api == Api::AnthropicMessages) headers.push_back("anthropic-version: 2026-10-21");
    std::string token, error, body;
    if (!add_credentials(cfg, "", headers, token, error)) return peer.refuse(403, error);
    const HttpResult r = http.fetch(models_address(cfg), headers, nullptr, body, stopping, kListTimeoutMs);
    if (r.aborted) return false;
    if (!r.error.empty()) return peer.unreachable(r.error);
    const bool ok = r.status >= 200 && r.status < 300;
    return peer.reply(r.status, ok ? body : r.error_body, r.retry_after);
  }

  bool serve_web(const Request& request, Peer& peer, HttpClient& http) {
    if (!cfg.web) return peer.refuse(403, "web search is turned off");
    if (!web_backend().accepts(request.body)) return peer.refuse(400, "not a web search");
    return forward(peer, http, web_backend().address(), web_backend().headers(web_key()), request.body, kWebTimeoutMs);
  }

  bool serve_one(const Request& request, Peer& peer, HttpClient& http) {
    const Route route = route_of(request, cfg.api);
    if (route == Route::None) return peer.refuse(404, "serane ssh doesn't pass this on");
    if (used.fetch_add(1) >= max_requests)
      return peer.refuse(403, "this session has made the " + std::to_string(max_requests) +
                                  " requests it may. Start again to continue, with --max-requests for more");
    if (route == Route::Model) return serve_model(request, peer, http);
    return route == Route::Web ? serve_web(request, peer, http) : serve_models(peer, http);
  }

  void serve(Connection& c) {
    Peer peer(c.fd);
    HttpClient http;  // kept for the connection, so the provider's stays open too
    Request request;
    while (!stopping && peer.read(request) && serve_one(request, peer, http)) {}
    std::lock_guard lock(mu);
    close(c.fd);
    c.fd = -1;
    c.done = true;
  }

  // Takes on a new connection, and lets go of those that have ended.
  void admit(int fd) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);  // macOS hands down the listener's flags
#ifdef SO_NOSIGPIPE
    const int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
    std::lock_guard lock(mu);
    connections.remove_if([](Connection& c) {
      if (!c.done) return false;
      c.thread.join();
      return true;
    });
    if (connections.size() >= kMaxConnections) {
      close(fd);
      return;
    }
    Connection& c = connections.emplace_back();
    c.fd = fd;
    try {
      c.thread = std::thread([this, &c] { serve(c); });
    } catch (const std::system_error&) {
      close(fd);
      connections.pop_back();
    }
  }

  void accept_all() {
    while (!stopping) {
      pollfd p{listener, POLLIN, 0};
      if (::poll(&p, 1, 100) <= 0) continue;
      if (const int fd = ::accept(listener, nullptr, nullptr); fd >= 0) admit(fd);
    }
  }

  bool listen_at(const std::string& where, std::string& error) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (where.size() >= sizeof address.sun_path) {
      error = "the socket's path is too long: " + where;
      return false;
    }
    std::memcpy(address.sun_path, where.c_str(), where.size() + 1);
    listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0 || bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 ||
        chmod(where.c_str(), 0600) != 0 || listen(listener, 16) != 0) {
      error = "can't listen on " + where + ": " + std::strerror(errno);
      return false;
    }
    fcntl(listener, F_SETFD, FD_CLOEXEC);
    fcntl(listener, F_SETFL, O_NONBLOCK);
    path = where;
    return true;
  }
};

Relay::Relay(const Config& cfg, int max_requests) : st_(std::make_unique<State>()) {
  st_->cfg = cfg;
  st_->max_requests = max_requests;
}

Relay::~Relay() { stop(); }

bool Relay::start(const std::string& path, std::string& error) {
  if (!st_->listen_at(path, error)) return false;
  // Threads started from here inherit this, so signals go to the main thread, which waits for ssh.
  sigset_t all, before;
  sigfillset(&all);
  pthread_sigmask(SIG_BLOCK, &all, &before);
  try {
    st_->accepting = std::thread([st = st_.get()] { st->accept_all(); });
  } catch (const std::system_error& e) {
    error = e.what();
  }
  pthread_sigmask(SIG_SETMASK, &before, nullptr);
  return error.empty();
}

void Relay::stop() {
  st_->stopping = true;
  if (st_->accepting.joinable()) st_->accepting.join();
  {
    std::lock_guard lock(st_->mu);
    for (const auto& c : st_->connections)
      if (c.fd >= 0) shutdown(c.fd, SHUT_RDWR);
  }
  for (auto& c : st_->connections) c.thread.join();  // nobody adds any now
  st_->connections.clear();
  if (st_->listener >= 0) close(std::exchange(st_->listener, -1));
  if (!st_->path.empty()) unlink(st_->path.c_str());
  st_->path.clear();
}

int Relay::model_requests() const { return st_->model; }
bool Relay::reached_limit() const { return st_->used > st_->max_requests; }

}  // namespace ax
