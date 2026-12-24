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
#include <vector>

#include "agent.hpp"
#include "http.hpp"
#include "json.hpp"
#include "provider.hpp"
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

std::string env(const char* name) {
  const char* v = std::getenv(name);
  return v ? v : "";
}

std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

struct Request {
  std::string method, path, body;
  std::vector<std::pair<std::string, std::string>> headers;  // names in lower case
  std::string header(std::string_view name) const {
    for (const auto& [k, v] : headers)
      if (k == name) return v;
    return "";
  }
};

// The other end of a connection from the server. Nothing it sends is trusted.
class Peer {
 public:
  explicit Peer(int fd) : fd_(fd) {}

  // False when the connection is over, or isn't speaking HTTP the way HttpClient does.
  bool read(Request& out) {
    out = {};
    size_t end;
    while ((end = in_.find("\r\n\r\n")) == std::string::npos)
      if (in_.size() > kMaxHead || !fill()) return false;
    if (end > kMaxHead) return false;
    const std::string head = in_.substr(0, end + 2);
    in_.erase(0, end + 4);
    const size_t line = head.find("\r\n");
    const size_t a = head.find(' '), b = head.find(' ', a + 1);
    if (a == std::string::npos || b == std::string::npos || b > line) return false;
    out.method = head.substr(0, a);
    out.path = head.substr(a + 1, b - a - 1);
    for (size_t at = line + 2; at < head.size();) {
      const size_t stop = head.find("\r\n", at), colon = head.find(':', at);
      if (colon == std::string::npos || colon > stop) return false;
      const size_t value = std::min(head.find_first_not_of(" \t", colon + 1), stop);
      std::string text = head.substr(value, stop - value);
      if (text.find_first_of(std::string_view("\r\n\0", 3)) != std::string::npos) return false;
      out.headers.emplace_back(lower(head.substr(at, colon - at)), std::move(text));
      at = stop + 2;
    }
    if (!out.header("transfer-encoding").empty()) return false;
    size_t length = 0;
    if (const std::string n = out.header("content-length"); !n.empty()) {
      const auto [stop, bad] = std::from_chars(n.data(), n.data() + n.size(), length);
      if (bad != std::errc() || stop != n.data() + n.size() || length > kMaxBody) return false;
    }
    while (in_.size() < length)
      if (!fill()) return false;
    out.body = in_.substr(0, length);
    in_.erase(0, length);
    return true;
  }

  bool send(std::string_view data) {
    while (!data.empty()) {
      const ssize_t n = ::send(fd_, data.data(), data.size(), 0);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      data.remove_prefix(static_cast<size_t>(n));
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

 private:
  bool fill() {
    char buf[65536];
    for (;;) {
      const ssize_t n = ::recv(fd_, buf, sizeof buf, 0);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      in_.append(buf, static_cast<size_t>(n));
      return true;
    }
  }

  int fd_;
  std::string in_;
};

// Sets `gone` when the server hangs up during a request, as it does when the user presses Ctrl-C there, so the
// provider's reply is stopped too.
class HangupWatch {
 public:
  HangupWatch(int fd, std::atomic<bool>& gone) {
    if (pipe(wake_) != 0) { wake_[0] = wake_[1] = -1; return; }
    for (const int end : wake_) fcntl(end, F_SETFD, FD_CLOEXEC);
    thread_ = std::thread([this, fd, &gone] {
      pollfd fds[2] = {{fd, POLLIN, 0}, {wake_[0], POLLIN, 0}};
      for (;;) {
        if (::poll(fds, 2, -1) < 0) {
          if (errno == EINTR) continue;
          return;
        }
        if (fds[1].revents) return;
        char c;
        if (fds[0].revents && ::recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT) <= 0) gone = true;
        if (fds[0].revents) return;
      }
    });
  }
  ~HangupWatch() {
    if (wake_[1] >= 0) close(wake_[1]);
    if (thread_.joinable()) thread_.join();
    if (wake_[0] >= 0) close(wake_[0]);
  }

 private:
  int wake_[2];
  std::thread thread_;
};

// What the pikachu on the server may say to the provider. Everything else about the request is decided here.
bool passed_on(const std::string& header) {
  static constexpr std::string_view allowed[] = {"content-type", "accept", "anthropic-version", "anthropic-beta",
                                                 "x-codex-exclude", "session-id", "x-client-request-id",
                                                 "x-opencode-session", "x-session-affinity"};
  return std::find(std::begin(allowed), std::end(allowed), header) != std::end(allowed);
}

}  // namespace

const std::string& relay_socket() {
  static const std::string path = env("PIKACHU_RELAY");
  return path;
}

std::string relay_provider() { return env("PIKACHU_RELAY_PROVIDER"); }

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
  std::mutex mu;
  std::list<Connection> connections;

  // Sends a request on and streams the reply back. False if the connection can't be used again.
  bool forward(Peer& peer, int fd, HttpClient& http, const std::string& url, const std::vector<std::string>& headers,
               const std::string& body, long timeout_ms, HttpResult& result, bool may_reject) {
    std::atomic<bool> gone{false};
    bool started = false;
    HangupWatch watch(fd, gone);
    result = http.post_stream(url, headers, body, [&](std::string_view data) {
      if (data.empty() || gone) return;
      if (!started && !peer.send("HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\ntransfer-encoding: chunked\r\n\r\n")) gone = true;
      started = true;
      char size[24];
      std::snprintf(size, sizeof size, "%zx\r\n", data.size());
      if (!peer.send(size) || !peer.send(data) || !peer.send("\r\n")) gone = true;
    }, gone, timeout_ms, &stopping);
    if (gone || stopping || result.aborted) return false;
    if (started) return result.error.empty() && peer.send("0\r\n\r\n");  // hanging up says the reply is incomplete
    if (!result.error.empty()) return peer.refuse(502, "your computer couldn't reach the provider: " + result.error);
    if (result.status == 401 && may_reject) return true;  // the caller tries again
    return peer.reply(result.status, result.error_body, result.retry_after);
  }

  bool serve_model(const Request& request, Peer& peer, int fd, HttpClient& http) {
    ++model;
    std::vector<std::string> plain;
    for (const auto& [name, value] : request.headers)
      if (passed_on(name)) plain.push_back(name + ": " + value);
    plain.insert(plain.end(), cfg.provider_headers.begin(), cfg.provider_headers.end());
    const std::string url = cfg.base_url + std::string(request_path(cfg.api));
    std::string rejected;
    for (;;) {
      std::vector<std::string> headers = plain;
      std::string token, error;
      if (!add_credentials(cfg, rejected, headers, token, error)) return peer.refuse(403, error);
      const bool may_reject = cfg.get_token && rejected.empty();
      HttpResult result;
      if (!forward(peer, fd, http, url, headers, request.body, 0, result, may_reject)) return false;
      if (result.status != 401 || !may_reject) return true;
      rejected = token;  // get another one, once
    }
  }

  bool serve_models(Peer& peer, HttpClient& http) {
    std::vector<std::string> headers = cfg.provider_headers;
    std::string token, error, body;
    if (cfg.api == Api::AnthropicMessages) headers.push_back("anthropic-version: 2026-10-21");
    if (!add_credentials(cfg, "", headers, token, error)) return peer.refuse(403, error);
    const HttpResult r = http.fetch(models_address(cfg), headers, nullptr, body, stopping, kListTimeoutMs);
    if (r.aborted) return false;
    if (!r.error.empty()) return peer.refuse(502, "your computer couldn't reach the provider: " + r.error);
    return peer.reply(r.status, r.status >= 200 && r.status < 300 ? body : r.error_body, r.retry_after);
  }

  bool serve_web(const Request& request, Peer& peer, int fd, HttpClient& http) {
    if (!cfg.web) return peer.refuse(403, "web search is turned off");
    if (!web_backend().accepts(request.body)) return peer.refuse(400, "not a web search");
    std::vector<std::string> headers = web_backend().headers(web_key());
    HttpResult result;
    return forward(peer, fd, http, web_backend().address(), headers, request.body, kWebTimeoutMs, result, false);
  }

  bool serve_one(const Request& request, Peer& peer, int fd, HttpClient& http) {
    const bool is_model = request.method == "POST" && request.path == "/model" + std::string(request_path(cfg.api));
    const bool is_web = request.method == "POST" && request.path == "/web";
    const bool is_list = request.method == "GET" && request.path == "/models";
    if (!is_model && !is_web && !is_list) return peer.refuse(404, "pikachu ssh doesn't pass this on");
    if (used.fetch_add(1) >= max_requests)
      return peer.refuse(403, "this session has made the " + std::to_string(max_requests) +
                                  " requests it may. Start again to continue, with --max-requests for more");
    return is_model ? serve_model(request, peer, fd, http) : is_web ? serve_web(request, peer, fd, http) : serve_models(peer, http);
  }

  void serve(Connection& c) {
    Peer peer(c.fd);
    HttpClient http;  // kept for the connection, so the provider's stays open too
    Request request;
    while (!stopping && peer.read(request) && serve_one(request, peer, c.fd, http)) {}
    std::lock_guard<std::mutex> lock(mu);
    close(c.fd);
    c.fd = -1;
    c.done = true;
  }

  void reap() {  // with mu held
    for (auto it = connections.begin(); it != connections.end();) {
      if (!it->done) { ++it; continue; }
      it->thread.join();
      it = connections.erase(it);
    }
  }

  void accept_all() {
    while (!stopping) {
      pollfd p{listener, POLLIN, 0};
      if (::poll(&p, 1, 100) <= 0) continue;
      const int fd = ::accept(listener, nullptr, nullptr);
      if (fd < 0) continue;
      fcntl(fd, F_SETFD, FD_CLOEXEC);
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
#ifdef SO_NOSIGPIPE
      const int on = 1;
      setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
      std::lock_guard<std::mutex> lock(mu);
      reap();
      if (connections.size() >= kMaxConnections) { close(fd); continue; }
      Connection& c = connections.emplace_back();
      c.fd = fd;
      try { c.thread = std::thread([this, &c] { serve(c); }); }
      catch (const std::system_error&) { close(fd); connections.pop_back(); }
    }
  }
};

Relay::Relay(const Config& cfg, int max_requests) : st_(std::make_unique<State>()) {
  st_->cfg = cfg;
  st_->max_requests = max_requests;
}

Relay::~Relay() { stop(); }

bool Relay::start(const std::string& path, std::string& error) {
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof address.sun_path) { error = "the socket's path is too long: " + path; return false; }
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  st_->listener = socket(AF_UNIX, SOCK_STREAM, 0);
  if (st_->listener < 0 || bind(st_->listener, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0 ||
      chmod(path.c_str(), 0600) != 0 || listen(st_->listener, 16) != 0) {
    error = "can't listen on " + path + ": " + std::strerror(errno);
    return false;
  }
  fcntl(st_->listener, F_SETFD, FD_CLOEXEC);
  fcntl(st_->listener, F_SETFL, O_NONBLOCK);
  st_->path = path;
  // Threads started from here inherit this, so signals go to the main thread, which waits for ssh.
  sigset_t all, before;
  sigfillset(&all);
  pthread_sigmask(SIG_BLOCK, &all, &before);
  try { st_->accepting = std::thread([st = st_.get()] { st->accept_all(); }); }
  catch (const std::system_error& e) { error = e.what(); }
  pthread_sigmask(SIG_SETMASK, &before, nullptr);
  return error.empty();
}

void Relay::stop() {
  st_->stopping = true;
  if (st_->accepting.joinable()) st_->accepting.join();
  {
    std::lock_guard<std::mutex> lock(st_->mu);
    for (auto& c : st_->connections)
      if (c.fd >= 0) shutdown(c.fd, SHUT_RDWR);
  }
  for (auto& c : st_->connections) c.thread.join();  // nobody adds any now
  st_->connections.clear();
  if (st_->listener >= 0) close(st_->listener);
  st_->listener = -1;
  if (!st_->path.empty()) unlink(st_->path.c_str());
  st_->path.clear();
}

int Relay::model_requests() const { return st_->model; }
bool Relay::reached_limit() const { return st_->used > st_->max_requests; }

}  // namespace ax
