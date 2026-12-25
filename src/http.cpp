#include "http.hpp"

#include <curl/curl.h>

#include "relay.hpp"
#include "rpc.hpp"
#include "tls_roots.hpp"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <system_error>

namespace ax {

namespace {

struct Ctx {
  CURL* curl;
  const std::function<void(std::string_view)>* on_data;
  const std::atomic<bool>* cancel;
  const std::atomic<bool>* cancel_too;  // may be null
  HttpResult* res;
};

size_t write_cb(char* ptr, size_t size, size_t nmemb, void* ud) {
  auto* c = static_cast<Ctx*>(ud);
  size_t len = size * nmemb;
  if (c->res->status == 0) curl_easy_getinfo(c->curl, CURLINFO_RESPONSE_CODE, &c->res->status);
  if (c->res->status >= 200 && c->res->status < 300) {
    (*c->on_data)(std::string_view(ptr, len));
  } else if (c->res->error_body.size() < 64 * 1024) {
    c->res->error_body.append(ptr, len);
  }
  return len;
}

size_t header_cb(char* buf, size_t size, size_t nitems, void* ud) {
  auto* c = static_cast<Ctx*>(ud);
  size_t len = size * nitems;
  std::string_view h(buf, len);
  if (h.rfind("HTTP/", 0) == 0) {
    c->res->status = 0;  // new response (e.g. after a redirect / 100)
    c->res->retry_after = -1;
    c->res->headers.clear();
    return len;
  }
  size_t colon = h.find(':');
  if (colon == std::string_view::npos) return len;
  std::string name(h.substr(0, colon));
  for (auto& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  std::string_view value = h.substr(colon + 1);
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
  while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || value.back() == ' '))
    value.remove_suffix(1);
  if (name == "retry-after") {
    std::string v(value);
    char* end = nullptr;
    double secs = std::strtod(v.c_str(), &end);
    if (end != v.c_str()) c->res->retry_after = secs;
  }
  c->res->headers.emplace_back(std::move(name), std::string(value));
  return len;
}

int progress_cb(void* ud, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  auto* c = static_cast<Ctx*>(ud);
  return c->cancel->load() || (c->cancel_too && c->cancel_too->load()) ? 1 : 0;
}

// Only advertise encodings this libcurl can actually decode: the static
// build (cmake/static.cmake) compiles zlib and brotli out, and a server
// that took "gzip, br" at face value would send a body we cannot read.
const char* accept_encoding() {
  static const char* const encodings = [] {
    const int features = curl_version_info(CURLVERSION_NOW)->features;
    const bool gzip = features & CURL_VERSION_LIBZ;
    const bool br = features & CURL_VERSION_BROTLI;
    return gzip && br ? "gzip, br" : gzip ? "gzip" : br ? "br" : nullptr;
  }();
  return encodings;
}

bool http2_supported() {
  static const bool supported = curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_HTTP2;
  return supported;
}

// What every request has in common. One made early has to match, or curl won't use its connection for the next.
void set_common(CURL* curl) {
  curl_easy_reset(curl);  // keeps the connection cache
  apply_tls_roots(curl);
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
  curl_easy_setopt(curl, CURLOPT_TCP_NODELAY, 1L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "serane/" SERANE_VERSION);
  // Compressed replies, decoded incrementally by curl, so streaming (SSE)
  // callbacks still fire as data arrives rather than at end of body.
  if (const char* encodings = accept_encoding())
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, encodings);
  // HTTP/2 over TLS where this libcurl has it (the static build compiles
  // nghttp2 out); 2TLS falls back to HTTP/1.1 for plain HTTP and whenever
  // ALPN does not agree on h2, so no server can be broken by asking.
  if (http2_supported()) curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
  // TLS session resumption for reconnects after the pooled connection has
  // gone stale. This is libcurl's default; say it out loud so a future
  // reset-related change cannot quietly turn it off. Connection reuse on
  // this handle remains the fast path.
  curl_easy_setopt(curl, CURLOPT_SSL_SESSIONID_CACHE, 1L);
}

// "https://host:port" of a URL, or "" if it doesn't look like one.
std::string server_of(const std::string& url) {
  const size_t scheme = url.find("://");
  return scheme == std::string::npos ? "" : url.substr(0, url.find_first_of("/?#", scheme + 3));
}

// curl drops connections that have been idle for longer than about two minutes, and servers may sooner.
constexpr auto kFresh = std::chrono::seconds(60);
constexpr long kEarlyTimeoutMs = 10000;
constexpr auto kHurry = std::chrono::milliseconds(1500);  // how long a request waits for one made early

struct Early {
  const std::atomic<bool>* hurry;
  std::chrono::steady_clock::time_point since{};
};

int early_progress_cb(void* ud, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  auto* e = static_cast<Early*>(ud);
  if (!e->hurry->load()) return 0;
  const auto now = std::chrono::steady_clock::now();
  if (e->since == std::chrono::steady_clock::time_point{}) e->since = now;
  return now - e->since > kHurry ? 1 : 0;
}

size_t ignore_cb(char*, size_t size, size_t nmemb, void*) { return size * nmemb; }

}  // namespace

HttpClient::HttpClient() : curl_(curl_easy_init()) {}

HttpClient::~HttpClient() {
  begin();
  if (curl_) curl_easy_cleanup(curl_);
}

void HttpClient::connect_early(const std::string& url) {
  const std::string server = server_of(url);
  std::lock_guard<std::mutex> g(mu_);
  if (!curl_ || server.empty() || busy_ || connecting_) return;
  const auto now = std::chrono::steady_clock::now();
  if (server == server_ && now - used_ < kFresh) return;
  if (early_.joinable()) early_.join();  // it has finished
  server_ = server;
  used_ = now;
  connecting_ = true;
  hurry_ = false;
  try {
    early_ = std::thread([this, server] {
      block_sigint();
      Early state{&hurry_};
      set_common(curl_);
      curl_easy_setopt(curl_, CURLOPT_URL, (server + "/").c_str());
      curl_easy_setopt(curl_, CURLOPT_NOBODY, 1L);
      curl_easy_setopt(curl_, CURLOPT_WRITEFUNCTION, ignore_cb);
      curl_easy_setopt(curl_, CURLOPT_TIMEOUT_MS, kEarlyTimeoutMs);
      curl_easy_setopt(curl_, CURLOPT_XFERINFOFUNCTION, early_progress_cb);
      curl_easy_setopt(curl_, CURLOPT_XFERINFODATA, &state);
      curl_easy_perform(curl_);  // if it fails, the request that follows connects itself, and says why
      connecting_ = false;
    });
  } catch (const std::system_error&) {
    connecting_ = false;
  }
}

void HttpClient::begin() {
  {
    std::lock_guard<std::mutex> g(mu_);
    busy_ = true;
  }
  hurry_ = true;
  if (early_.joinable()) early_.join();
}

void HttpClient::end() {
  std::lock_guard<std::mutex> g(mu_);
  busy_ = false;
  used_ = std::chrono::steady_clock::now();
}

HttpResult HttpClient::post_stream(const std::string& url, const std::vector<std::string>& headers,
                                   const std::string& body,
                                   const std::function<void(std::string_view)>& on_data,
                                   const std::atomic<bool>& cancel, long timeout_ms,
                                   const std::atomic<bool>* cancel_too) {
  return perform(url, headers, &body, on_data, cancel, timeout_ms, cancel_too);
}

HttpResult HttpClient::fetch(const std::string& url, std::vector<std::string> headers, const std::string* form,
                             std::string& body, const std::atomic<bool>& cancel, long timeout_ms) {
  constexpr size_t kMaxBody = 16 << 20;
  body.clear();
  headers.push_back("accept: application/json");
  if (form) headers.push_back("content-type: application/x-www-form-urlencoded");
  HttpResult r = perform(url, headers, form, [&](std::string_view d) {
    if (body.size() <= kMaxBody) body.append(d);
  }, cancel, timeout_ms);
  if (body.size() > kMaxBody) r.error = "the reply is too large";
  return r;
}

HttpResult HttpClient::perform(const std::string& url, const std::vector<std::string>& headers, const std::string* body,
                               const std::function<void(std::string_view)>& on_data, const std::atomic<bool>& cancel,
                               long timeout_ms, const std::atomic<bool>* cancel_too) {
  HttpResult res;
  if (!curl_) {
    res.error = "curl_easy_init failed";
    return res;
  }
  begin();
  set_common(curl_);

  curl_slist* hl = nullptr;
  for (const auto& h : headers) hl = curl_slist_append(hl, h.c_str());
  hl = curl_slist_append(hl, "Expect:");  // skip the 100-continue round trip

  if (relayed() && url.starts_with(kRelayOrigin)) {
    curl_easy_setopt(curl_, CURLOPT_UNIX_SOCKET_PATH, relay_socket().c_str());
    curl_easy_setopt(curl_, CURLOPT_PROXY, "");  // the server's own proxy has no part in this
  }

  Ctx ctx{curl_, &on_data, &cancel, cancel_too, &res};
  curl_easy_setopt(curl_, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl_, CURLOPT_HTTPHEADER, hl);
  if (body) {
    curl_easy_setopt(curl_, CURLOPT_POST, 1L);
    curl_easy_setopt(curl_, CURLOPT_POSTFIELDS, body->data());
    curl_easy_setopt(curl_, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body->size()));
  }
  curl_easy_setopt(curl_, CURLOPT_WRITEFUNCTION, write_cb);
  curl_easy_setopt(curl_, CURLOPT_WRITEDATA, &ctx);
  curl_easy_setopt(curl_, CURLOPT_HEADERFUNCTION, header_cb);
  curl_easy_setopt(curl_, CURLOPT_HEADERDATA, &ctx);
  curl_easy_setopt(curl_, CURLOPT_XFERINFOFUNCTION, progress_cb);
  curl_easy_setopt(curl_, CURLOPT_XFERINFODATA, &ctx);
  curl_easy_setopt(curl_, CURLOPT_CONNECTTIMEOUT, 30L);
  if (timeout_ms > 0) {
    curl_easy_setopt(curl_, CURLOPT_TIMEOUT_MS, timeout_ms);
  } else {
    // The API sends pings on long streams; treat 5 silent minutes as dead.
    curl_easy_setopt(curl_, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl_, CURLOPT_LOW_SPEED_TIME, 300L);
  }

  CURLcode rc = curl_easy_perform(curl_);
  long status = 0;
  curl_easy_getinfo(curl_, CURLINFO_RESPONSE_CODE, &status);
  if (status) res.status = status;
  if (rc == CURLE_ABORTED_BY_CALLBACK) {
    res.aborted = true;
  } else if (rc != CURLE_OK) {
    res.error = curl_easy_strerror(rc);
  }
  curl_slist_free_all(hl);
  {
    std::lock_guard<std::mutex> g(mu_);
    server_ = rc == CURLE_OK ? server_of(url) : "";  // after a failure, connect again
  }
  end();
  return res;
}

void SseParser::feed(std::string_view chunk) {
  buf_.append(chunk);
  size_t start = 0;
  for (;;) {
    size_t nl = buf_.find('\n', start);
    if (nl == std::string::npos) break;
    std::string_view l(buf_.data() + start, nl - start);
    if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
    line(l);
    start = nl + 1;
  }
  buf_.erase(0, start);
}

void SseParser::line(std::string_view l) {
  if (l.empty()) {
    if (has_data_ || !event_.empty()) handler_(event_, data_);
    event_.clear();
    data_.clear();
    has_data_ = false;
    return;
  }
  if (l[0] == ':') return;  // comment
  size_t colon = l.find(':');
  std::string_view field = l.substr(0, colon);
  std::string_view value = colon == std::string_view::npos ? std::string_view() : l.substr(colon + 1);
  if (!value.empty() && value[0] == ' ') value.remove_prefix(1);
  if (field == "event") {
    event_.assign(value);
  } else if (field == "data") {
    if (has_data_) data_.push_back('\n');
    data_.append(value);
    has_data_ = true;
  }
}

}  // namespace ax
