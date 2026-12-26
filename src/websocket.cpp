#include "websocket.hpp"

#include <curl/curl.h>
#include <poll.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <random>
#include <utility>

#include "chatgpt.hpp"  // base64url
#include "tls_roots.hpp"
#include "util.hpp"

namespace ax {

namespace {

constexpr size_t kMaxMessage = 64u << 20;  // a reply's events are small; this only stops a runaway peer
constexpr size_t kMaxHandshake = 64u << 10;
constexpr long kConnectSeconds = 15;
constexpr long kUpgradeQuietMs = 15000;
constexpr long kRefusalQuietMs = 10000;  // for the body of a refused upgrade
constexpr int kSendWaitMs = 30000;
constexpr int kReceivePollMs = 100;  // short, so a cancel is noticed quickly
constexpr const char* kClosed = "the connection is closed";
constexpr const char* kTooLarge = "a WebSocket message was too large";

enum Opcode { kContinuation = 0x0, kText = 0x1, kClose = 0x8, kPing = 0x9, kPong = 0xA };

CURL* handle(void* p) { return static_cast<CURL*>(p); }

std::mt19937& rng() {
  thread_local std::mt19937 g{std::random_device{}()};
  return g;
}

std::string base64(std::string_view data) {
  std::string out = base64url(data);
  for (char& c : out) c = c == '-' ? '+' : c == '_' ? '/' : c;
  out.append((4 - out.size() % 4) % 4, '=');
  return out;
}

bool wait_for_socket(CURL* c, short events, int timeout_ms) {
  curl_socket_t fd = CURL_SOCKET_BAD;
  curl_easy_getinfo(c, CURLINFO_ACTIVESOCKET, &fd);
  pollfd p{fd, events, 0};
  return poll(&p, 1, timeout_ms) > 0;
}

// ---- the upgrade ----

// What the request line and Host header need from an http(s) address.
struct Address {
  std::string host, path;  // with the port and the query, if any
};

bool parse_address(const std::string& url, Address& out) {
  const std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> parsed(curl_url(), curl_url_cleanup);
  const auto part = [&](CURLUPart which, std::string& value) {
    char* text = nullptr;
    const bool ok = curl_url_get(parsed.get(), which, &text, 0) == CURLUE_OK;
    if (text) value = text;
    curl_free(text);
    return ok && text;
  };
  if (curl_url_set(parsed.get(), CURLUPART_URL, url.c_str(), 0) != CURLUE_OK || !part(CURLUPART_HOST, out.host))
    return false;
  std::string port, query;
  if (part(CURLUPART_PORT, port)) out.host += ":" + port;
  if (!part(CURLUPART_PATH, out.path)) out.path = "/";
  if (part(CURLUPART_QUERY, query)) out.path += "?" + query;
  return true;
}

void set_options(CURL* c, const std::string& url) {
  apply_tls_roots(c);
  curl_easy_setopt(c, CURLOPT_URL, url.c_str());
  curl_easy_setopt(c, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);  // the upgrade is HTTP/1.1 only
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, kConnectSeconds);
  for (const CURLoption on : {CURLOPT_CONNECT_ONLY, CURLOPT_TCP_KEEPALIVE, CURLOPT_TCP_NODELAY, CURLOPT_NOSIGNAL})
    curl_easy_setopt(c, on, 1L);
}

std::string upgrade_request(const Address& to, const std::vector<std::string>& headers) {
  std::string nonce(16, '\0');
  for (char& ch : nonce) ch = static_cast<char>(rng()() & 0xff);
  std::string out = "GET " + to.path + " HTTP/1.1\r\nHost: " + to.host +
                    "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " +
                    base64(nonce) + "\r\nUser-Agent: serane/" SERANE_VERSION "\r\n";
  for (const std::string& header : headers) {
    const std::string name = lowered(header.substr(0, header.find(':')));
    if (name == "content-type" || name == "accept") continue;  // for the HTTP request, not the upgrade
    out += header + "\r\n";
  }
  return out + "\r\n";
}

// Fills in the status and headers from a response's head, and returns its Content-Length (0 without one).
size_t read_head(std::string_view head, HttpResult& result) {
  const auto next_line = [&head] {
    const size_t end = head.find("\r\n");
    const std::string line(head.substr(0, end));
    head.remove_prefix(end == std::string_view::npos ? head.size() : end + 2);
    return line;
  };
  const std::string status_line = next_line();
  const size_t space = status_line.find(' ');
  result.status = space == std::string::npos ? 0 : std::strtol(status_line.c_str() + space + 1, nullptr, 10);
  size_t content_length = 0;
  while (!head.empty()) {
    const std::string line = next_line();
    const size_t colon = line.find(':');
    if (colon == std::string::npos) continue;
    std::string value = line.substr(colon + 1);
    value.erase(0, value.find_first_not_of(' '));
    const std::string name = lowered(line.substr(0, colon));
    if (name == "retry-after") result.retry_after = std::strtod(value.c_str(), nullptr);
    if (name == "content-length") content_length = std::strtoul(value.c_str(), nullptr, 10);
    result.headers.emplace_back(name, value);
  }
  return content_length;
}

// ---- frames ----

// How many bytes of extended length follow a length byte.
size_t extended_bytes(uint64_t short_length) { return short_length == 126 ? 2 : short_length == 127 ? 8 : 0; }

// A client's frame: final, and masked.
std::string make_frame(int opcode, std::string_view payload) {
  std::string frame;
  frame.reserve(payload.size() + 14);
  frame += static_cast<char>(0x80 | opcode);
  const uint64_t n = payload.size();
  const uint64_t short_length = n < 126 ? n : n <= 0xffff ? 126 : 127;
  frame += static_cast<char>(0x80 | short_length);
  for (size_t i = extended_bytes(short_length); i-- > 0;) frame += static_cast<char>((n >> (8 * i)) & 0xff);
  const uint32_t key = rng()();
  char mask[4];
  for (int i = 0; i < 4; ++i) mask[i] = static_cast<char>(key >> (24 - 8 * i));
  frame.append(mask, 4);
  for (size_t i = 0; i < payload.size(); ++i) frame += static_cast<char>(payload[i] ^ mask[i & 3]);
  return frame;
}

struct Frame {
  bool fin = false;
  int opcode = 0;
  std::string payload;
};

enum class Parsed { Incomplete, Whole, TooLarge };

// Moves the first frame of `in` to `out`, if all of it has arrived.
Parsed take_frame(std::string& in, Frame& out) {
  if (in.size() < 2) return Parsed::Incomplete;
  const auto first = static_cast<unsigned char>(in[0]), second = static_cast<unsigned char>(in[1]);
  const bool masked = second & 0x80;  // servers shouldn't mask, but unmask if one does
  uint64_t length = second & 0x7f;
  const size_t extended = extended_bytes(length);
  const size_t header = 2 + extended + (masked ? 4 : 0);
  if (in.size() < header) return Parsed::Incomplete;
  if (extended) {
    length = 0;
    for (size_t i = 0; i < extended; ++i) length = (length << 8) | static_cast<unsigned char>(in[2 + i]);
  }
  if (length > kMaxMessage) return Parsed::TooLarge;
  const size_t whole = header + static_cast<size_t>(length);
  if (in.size() < whole) return Parsed::Incomplete;
  out.fin = first & 0x80;
  out.opcode = first & 0x0f;
  out.payload = in.substr(header, static_cast<size_t>(length));
  if (masked)
    for (size_t i = 0; i < out.payload.size(); ++i) out.payload[i] ^= in[header - 4 + (i & 3)];
  in.erase(0, whole);
  return Parsed::Whole;
}

}  // namespace

std::string websocket_url(const std::string& http_url) {
  static constexpr std::pair<std::string_view, const char*> kSchemes[] = {{"https://", "wss://"}, {"http://", "ws://"}};
  for (const auto& [from, to] : kSchemes)
    if (http_url.rfind(from, 0) == 0) return to + http_url.substr(from.size());
  return http_url;
}

WebSocket::WebSocket() = default;

WebSocket::~WebSocket() { close(); }

void WebSocket::close() {
  if (!curl_) return;
  if (open_) {
    std::string ignored;
    send_frame(kClose, std::string_view("\x03\xe8", 2), ignored);  // 1000: normal closure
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
  // Also for leaving after connecting: no close frame is sent, as the upgrade hasn't happened.
  const auto give_up = [&](std::string why) {
    result.error = std::move(why);
    open_ = false;
    close();
    return false;
  };
  const bool tls = url.rfind("wss://", 0) == 0;
  if (!tls && url.rfind("ws://", 0) != 0) return give_up("not a WebSocket address");
  const std::string http_url = (tls ? "https://" : "http://") + url.substr(tls ? 6 : 5);
  Address address;
  if (!parse_address(http_url, address)) return give_up("invalid WebSocket address");

  curl_ = curl_easy_init();
  if (!curl_) return give_up("curl_easy_init failed");
  set_options(handle(curl_), http_url);
  if (const CURLcode rc = curl_easy_perform(handle(curl_)); rc != CURLE_OK) return give_up(curl_easy_strerror(rc));
  reached_ = true;

  open_ = true;  // so that the request can be sent and the answer read
  std::string error;
  bool aborted = false;
  if (!send_raw(upgrade_request(address, headers), error)) return give_up(error);
  size_t end;
  while ((end = in_.find("\r\n\r\n")) == std::string::npos) {
    if (in_.size() > kMaxHandshake || !fill(cancel, nullptr, kUpgradeQuietMs, error, aborted)) {
      result.aborted = aborted;
      return give_up(aborted ? "" : error.empty() ? "invalid WebSocket handshake" : error);
    }
  }
  const std::string head = in_.substr(0, end);
  in_.erase(0, end + 4);
  size_t content_length = read_head(head, result);
  if (result.status == 101 && lowered(result.header("upgrade")) == "websocket") {
    opened_ = std::chrono::steady_clock::now();
    return true;
  }
  content_length = std::min(content_length, kMaxHandshake);
  while (in_.size() < content_length && fill(cancel, nullptr, kRefusalQuietMs, error, aborted)) {}
  result.error_body = in_.substr(0, content_length ? content_length : in_.size());
  if (result.status != 101) return give_up("");
  result.status = 0;
  return give_up("the server didn't switch to WebSocket");
}

bool WebSocket::send_raw(std::string_view data, std::string& error) {
  CURL* c = handle(curl_);
  while (!data.empty()) {
    size_t sent = 0;
    const CURLcode rc = curl_easy_send(c, data.data(), data.size(), &sent);
    if (rc == CURLE_OK) {
      data.remove_prefix(sent);
    } else if (rc != CURLE_AGAIN) {
      error = curl_easy_strerror(rc);
      return false;
    } else if (!wait_for_socket(c, POLLOUT, kSendWaitMs)) {
      error = "timed out sending";
      return false;
    }
  }
  return true;
}

bool WebSocket::fill(const std::atomic<bool>& cancel, const std::atomic<bool>* cancel_too, long quiet_ms,
                     std::string& error, bool& aborted) {
  CURL* c = handle(curl_);
  const auto quiet_since = std::chrono::steady_clock::now();
  const auto cancelled = [&] { return cancel.load() || (cancel_too && cancel_too->load()); };
  while (!cancelled()) {
    char buf[16384];
    size_t got = 0;
    const CURLcode rc = curl_easy_recv(c, buf, sizeof buf, &got);
    if (rc == CURLE_OK && got > 0) {
      in_.append(buf, got);
      return true;
    }
    if (rc != CURLE_AGAIN) {
      error = rc == CURLE_OK ? "the server closed the connection" : curl_easy_strerror(rc);
      return false;
    }
    if (quiet_ms > 0 && std::chrono::steady_clock::now() - quiet_since > std::chrono::milliseconds(quiet_ms)) {
      error = "the server stopped responding";
      return false;
    }
    wait_for_socket(c, POLLIN, kReceivePollMs);
  }
  aborted = true;
  return false;
}

bool WebSocket::send_frame(int opcode, std::string_view payload, std::string& error) {
  return send_raw(make_frame(opcode, payload), error);
}

bool WebSocket::send_text(std::string_view text, std::string& error) {
  if (!is_open()) {
    error = kClosed;
    return false;
  }
  if (send_frame(kText, text, error)) return true;
  open_ = false;
  return false;
}

bool WebSocket::receive(std::string& message, const std::atomic<bool>& cancel, const std::atomic<bool>* cancel_too,
                        long quiet_ms, std::string& error, bool& aborted) {
  message.clear();
  aborted = false;
  if (!is_open()) {
    error = kClosed;
    return false;
  }
  const auto fail = [&](std::string why) {
    error = std::move(why);
    open_ = false;
    return false;
  };
  Frame frame;
  for (;;) {
    const Parsed parsed = take_frame(in_, frame);
    if (parsed == Parsed::TooLarge) return fail(kTooLarge);
    if (parsed == Parsed::Incomplete) {
      if (!fill(cancel, cancel_too, quiet_ms, error, aborted)) return fail(error);
      continue;
    }
    switch (frame.opcode) {
      case kPing:
        if (!send_frame(kPong, frame.payload, error)) return fail(error);
        break;
      case kPong: break;
      case kClose: {
        std::string ignored, why = "the server closed the connection";
        send_frame(kClose, frame.payload.substr(0, 2), ignored);  // echo its code
        if (frame.payload.size() > 2) why += ": " + frame.payload.substr(2);
        return fail(why);
      }
      case kContinuation:
      case kText:
        message += frame.payload;
        if (message.size() > kMaxMessage) return fail(kTooLarge);
        if (frame.fin) return true;
        break;
      default: return fail("unexpected WebSocket frame");
    }
  }
}

}  // namespace ax
