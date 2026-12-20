#include "websocket.hpp"

#include <curl/curl.h>
#include <poll.h>

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <random>

#include "chatgpt.hpp"  // base64url
#include "tls_roots.hpp"

namespace ax {

namespace {

constexpr size_t kMaxMessage = 64u << 20;  // a reply's events are small; this only stops a runaway peer
constexpr size_t kMaxHandshake = 64u << 10;

CURL* handle(void* p) { return static_cast<CURL*>(p); }

std::mt19937& rng() {
  thread_local std::mt19937 g{std::random_device{}()};
  return g;
}

std::string lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

std::string base64(std::string_view data) {
  std::string out = base64url(data);
  for (char& c : out) c = c == '-' ? '+' : c == '_' ? '/' : c;
  while (out.size() % 4) out += '=';
  return out;
}

}  // namespace

std::string websocket_url(const std::string& http_url) {
  if (http_url.rfind("https://", 0) == 0) return "wss://" + http_url.substr(8);
  if (http_url.rfind("http://", 0) == 0) return "ws://" + http_url.substr(7);
  return http_url;
}

WebSocket::WebSocket() = default;

WebSocket::~WebSocket() { close(); }

void WebSocket::close() {
  if (!curl_) return;
  if (open_) {
    std::string ignored;
    send_frame(0x8, std::string_view("\x03\xe8", 2), ignored);  // 1000: normal closure
  }
  curl_easy_cleanup(handle(curl_));
  curl_ = nullptr;
  open_ = false;
  in_.clear();
}

bool WebSocket::open(const std::string& url, const std::vector<std::string>& headers, const std::atomic<bool>& cancel,
                     HttpResult& result) {
  close();
  result = {};
  reached_ = false;
  const bool tls = url.rfind("wss://", 0) == 0;
  if (!tls && url.rfind("ws://", 0) != 0) {
    result.error = "not a WebSocket address";
    return false;
  }
  const std::string http_url = (tls ? "https://" : "http://") + url.substr(tls ? 6 : 5);
  std::string host, path;
  {
    CURLU* u = curl_url();
    char *h = nullptr, *p = nullptr, *q = nullptr, *port = nullptr;
    if (curl_url_set(u, CURLUPART_URL, http_url.c_str(), 0) != CURLUE_OK || curl_url_get(u, CURLUPART_HOST, &h, 0) != CURLUE_OK) {
      curl_url_cleanup(u);
      result.error = "invalid WebSocket address";
      return false;
    }
    curl_url_get(u, CURLUPART_PATH, &p, 0);
    curl_url_get(u, CURLUPART_QUERY, &q, 0);
    curl_url_get(u, CURLUPART_PORT, &port, 0);
    host = h;
    if (port) host += std::string(":") + port;
    path = p ? p : "/";
    if (q) path += std::string("?") + q;
    curl_free(h), curl_free(p), curl_free(q), curl_free(port);
    curl_url_cleanup(u);
  }

  curl_ = curl_easy_init();
  if (!curl_) {
    result.error = "curl_easy_init failed";
    return false;
  }
  CURL* c = handle(curl_);
  apply_tls_roots(c);
  curl_easy_setopt(c, CURLOPT_URL, http_url.c_str());
  curl_easy_setopt(c, CURLOPT_CONNECT_ONLY, 1L);
  curl_easy_setopt(c, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);  // the upgrade is HTTP/1.1 only
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
  curl_easy_setopt(c, CURLOPT_TCP_NODELAY, 1L);
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  if (const CURLcode rc = curl_easy_perform(c); rc != CURLE_OK) {
    result.error = curl_easy_strerror(rc);
    close();
    return false;
  }
  reached_ = true;

  std::string nonce(16, '\0');
  for (char& ch : nonce) ch = static_cast<char>(rng()() & 0xff);
  std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + host +
                    "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " +
                    base64(nonce) + "\r\nUser-Agent: pikachu/" PIKACHU_VERSION "\r\n";
  for (const std::string& h : headers) {
    const std::string name = lower(h.substr(0, h.find(':')));
    if (name == "content-type" || name == "accept") continue;  // for the HTTP request, not the upgrade
    req += h + "\r\n";
  }
  req += "\r\n";
  open_ = true;  // so close() frames a close if anything below fails after the upgrade
  std::string error;
  bool aborted = false;
  if (!send_raw(req, error)) {
    open_ = false;
    result.error = error;
    close();
    return false;
  }
  size_t end;
  while ((end = in_.find("\r\n\r\n")) == std::string::npos) {
    if (in_.size() > kMaxHandshake || !fill(cancel, nullptr, 15000, error, aborted)) {
      open_ = false;
      result.aborted = aborted;
      result.error = aborted ? "" : error.empty() ? "invalid WebSocket handshake" : error;
      close();
      return false;
    }
  }
  const std::string head = in_.substr(0, end);
  in_.erase(0, end + 4);
  size_t line_end = head.find("\r\n");
  const std::string status_line = head.substr(0, line_end);
  const size_t sp = status_line.find(' ');
  result.status = sp == std::string::npos ? 0 : std::strtol(status_line.c_str() + sp + 1, nullptr, 10);
  size_t content_length = 0;
  while (line_end != std::string::npos) {
    const size_t start = line_end + 2;
    line_end = head.find("\r\n", start);
    const std::string line = head.substr(start, line_end == std::string::npos ? std::string::npos : line_end - start);
    const size_t colon = line.find(':');
    if (colon == std::string::npos) continue;
    std::string value = line.substr(colon + 1);
    while (!value.empty() && value.front() == ' ') value.erase(0, 1);
    const std::string name = lower(line.substr(0, colon));
    if (name == "retry-after") result.retry_after = std::strtod(value.c_str(), nullptr);
    if (name == "content-length") content_length = std::strtoul(value.c_str(), nullptr, 10);
    result.headers.emplace_back(name, value);
  }
  if (result.status != 101 || lower(result.header("upgrade")) != "websocket") {
    open_ = false;
    content_length = std::min(content_length, kMaxHandshake);
    while (in_.size() < content_length && fill(cancel, nullptr, 10000, error, aborted)) {}
    result.error_body = in_.substr(0, content_length ? content_length : in_.size());
    if (result.status == 101) result.status = 0, result.error = "the server didn't switch to WebSocket";
    close();
    return false;
  }
  opened_ = std::chrono::steady_clock::now();
  return true;
}

bool WebSocket::send_raw(std::string_view data, std::string& error) {
  CURL* c = handle(curl_);
  while (!data.empty()) {
    size_t sent = 0;
    const CURLcode rc = curl_easy_send(c, data.data(), data.size(), &sent);
    if (rc == CURLE_AGAIN) {
      curl_socket_t fd = CURL_SOCKET_BAD;
      curl_easy_getinfo(c, CURLINFO_ACTIVESOCKET, &fd);
      pollfd p{fd, POLLOUT, 0};
      if (poll(&p, 1, 30000) <= 0) {
        error = "timed out sending";
        return false;
      }
      continue;
    }
    if (rc != CURLE_OK) {
      error = curl_easy_strerror(rc);
      return false;
    }
    data.remove_prefix(sent);
  }
  return true;
}

bool WebSocket::fill(const std::atomic<bool>& cancel, const std::atomic<bool>* cancel_too, long quiet_ms,
                     std::string& error, bool& aborted) {
  CURL* c = handle(curl_);
  auto quiet_since = std::chrono::steady_clock::now();
  for (;;) {
    if (cancel.load() || (cancel_too && cancel_too->load())) {
      aborted = true;
      return false;
    }
    char buf[16384];
    size_t got = 0;
    const CURLcode rc = curl_easy_recv(c, buf, sizeof buf, &got);
    if (rc == CURLE_OK) {
      if (got == 0) {
        error = "the server closed the connection";
        return false;
      }
      in_.append(buf, got);
      return true;
    }
    if (rc != CURLE_AGAIN) {
      error = curl_easy_strerror(rc);
      return false;
    }
    if (quiet_ms > 0 && std::chrono::steady_clock::now() - quiet_since > std::chrono::milliseconds(quiet_ms)) {
      error = "the server stopped responding";
      return false;
    }
    curl_socket_t fd = CURL_SOCKET_BAD;
    curl_easy_getinfo(c, CURLINFO_ACTIVESOCKET, &fd);
    pollfd p{fd, POLLIN, 0};
    poll(&p, 1, 100);  // short, so a cancel is noticed quickly
  }
}

bool WebSocket::send_frame(int opcode, std::string_view payload, std::string& error) {
  std::string frame;
  frame.reserve(payload.size() + 14);
  frame += static_cast<char>(0x80 | opcode);
  const uint64_t n = payload.size();
  if (n < 126) {
    frame += static_cast<char>(0x80 | n);
  } else if (n <= 0xffff) {
    frame += static_cast<char>(0x80 | 126);
    frame += static_cast<char>(n >> 8), frame += static_cast<char>(n & 0xff);
  } else {
    frame += static_cast<char>(0x80 | 127);
    for (int shift = 56; shift >= 0; shift -= 8) frame += static_cast<char>((n >> shift) & 0xff);
  }
  const uint32_t key = rng()();
  const char mask[4] = {static_cast<char>(key >> 24), static_cast<char>(key >> 16), static_cast<char>(key >> 8),
                        static_cast<char>(key)};
  frame.append(mask, 4);
  for (size_t i = 0; i < payload.size(); ++i) frame += static_cast<char>(payload[i] ^ mask[i & 3]);
  return send_raw(frame, error);
}

bool WebSocket::send_text(std::string_view text, std::string& error) {
  if (!is_open()) {
    error = "the connection is closed";
    return false;
  }
  if (send_frame(0x1, text, error)) return true;
  open_ = false;
  return false;
}

bool WebSocket::receive(std::string& message, const std::atomic<bool>& cancel, const std::atomic<bool>* cancel_too,
                        long quiet_ms, std::string& error, bool& aborted) {
  message.clear();
  aborted = false;
  if (!is_open()) {
    error = "the connection is closed";
    return false;
  }
  auto fail = [&] {
    open_ = false;
    return false;
  };
  for (;;) {
    // A whole frame header and payload, or read more.
    size_t need = 2;
    uint64_t len = 0;
    size_t header = 0;
    bool have = false;
    if (in_.size() >= 2) {
      const auto b1 = static_cast<unsigned char>(in_[1]);
      len = b1 & 0x7f;
      header = 2 + (len == 126 ? 2 : len == 127 ? 8 : 0) + ((b1 & 0x80) ? 4 : 0);
      need = header;
      if (in_.size() >= header) {
        if (len == 126) len = (uint64_t(static_cast<unsigned char>(in_[2])) << 8) | static_cast<unsigned char>(in_[3]);
        else if (len == 127) {
          len = 0;
          for (int i = 0; i < 8; ++i) len = (len << 8) | static_cast<unsigned char>(in_[2 + i]);
        }
        if (len > kMaxMessage) {
          error = "a WebSocket message was too large";
          return fail();
        }
        need = header + static_cast<size_t>(len);
        have = in_.size() >= need;
      }
    }
    if (!have) {
      if (!fill(cancel, cancel_too, quiet_ms, error, aborted)) return fail();
      continue;
    }
    const auto b0 = static_cast<unsigned char>(in_[0]);
    const bool fin = b0 & 0x80;
    const int opcode = b0 & 0x0f;
    std::string payload = in_.substr(header, static_cast<size_t>(len));
    if (static_cast<unsigned char>(in_[1]) & 0x80) {  // servers shouldn't mask, but unmask if one does
      const std::string mask = in_.substr(header - 4, 4);
      for (size_t i = 0; i < payload.size(); ++i) payload[i] ^= mask[i & 3];
    }
    in_.erase(0, need);
    switch (opcode) {
      case 0x9:  // ping
        if (!send_frame(0xA, payload, error)) return fail();
        continue;
      case 0xA:  // pong
        continue;
      case 0x8: {  // close
        std::string ignored;
        send_frame(0x8, payload.substr(0, 2), ignored);
        error = "the server closed the connection";
        if (payload.size() > 2) error += ": " + payload.substr(2);
        return fail();
      }
      case 0x0:
      case 0x1:
        message += payload;
        if (message.size() > kMaxMessage) {
          error = "a WebSocket message was too large";
          return fail();
        }
        if (fin) return true;
        continue;
      default:
        error = "unexpected WebSocket frame";
        return fail();
    }
  }
}

}  // namespace ax
