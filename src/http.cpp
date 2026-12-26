#include "http.hpp"

#include <curl/curl.h>

#include "relay.hpp"
#include "rpc.hpp"
#include "tls_roots.hpp"
#include "util.hpp"

#include <cstdlib>
#include <system_error>

namespace ax {

namespace {

constexpr size_t kMaxErrorBody = 64 * 1024;
constexpr long kConnectSeconds = 30, kQuietSeconds = 300;

// The callbacks of one request, and where what it gets goes.
class Exchange {
 public:
  Exchange(CURL* curl, const std::function<void(std::string_view)>& on_data, const std::atomic<bool>& cancel,
           const std::atomic<bool>* cancel_too, HttpResult& result)
      : curl_(curl), on_data_(on_data), cancel_(cancel), cancel_too_(cancel_too), result_(result) {}

  void listen() {
    curl_easy_setopt(curl_, CURLOPT_WRITEFUNCTION, write);
    curl_easy_setopt(curl_, CURLOPT_WRITEDATA, this);
    curl_easy_setopt(curl_, CURLOPT_HEADERFUNCTION, header);
    curl_easy_setopt(curl_, CURLOPT_HEADERDATA, this);
    curl_easy_setopt(curl_, CURLOPT_XFERINFOFUNCTION, progress);
    curl_easy_setopt(curl_, CURLOPT_XFERINFODATA, this);
  }

 private:
  static size_t write(char* data, size_t size, size_t count, void* self) {
    static_cast<Exchange*>(self)->body({data, size * count});
    return size * count;
  }
  static size_t header(char* data, size_t size, size_t count, void* self) {
    static_cast<Exchange*>(self)->header_line({data, size * count});
    return size * count;
  }
  static int progress(void* self, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* e = static_cast<Exchange*>(self);
    return e->cancel_.load() || (e->cancel_too_ && e->cancel_too_->load()) ? 1 : 0;
  }

  // A 2xx reply is handed on; of any other, the start is kept to say what went wrong.
  void body(std::string_view data) {
    if (result_.status == 0) curl_easy_getinfo(curl_, CURLINFO_RESPONSE_CODE, &result_.status);
    if (result_.status >= 200 && result_.status < 300) on_data_(data);
    else if (result_.error_body.size() < kMaxErrorBody) result_.error_body.append(data);
  }

  void header_line(std::string_view line) {
    if (line.starts_with("HTTP/")) {  // a new response, e.g. after 100 Continue
      result_.status = 0;
      result_.retry_after = -1;
      result_.headers.clear();
      return;
    }
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) return;
    std::string name = lowered(line.substr(0, colon));
    std::string value(trimmed_view(line.substr(colon + 1)));
    if (name == "retry-after") {
      char* end = nullptr;
      const double seconds = std::strtod(value.c_str(), &end);
      if (end != value.c_str()) result_.retry_after = seconds;
    }
    result_.headers.emplace_back(std::move(name), std::move(value));
  }

  CURL* curl_;
  const std::function<void(std::string_view)>& on_data_;
  const std::atomic<bool>& cancel_;
  const std::atomic<bool>* cancel_too_;  // may be null
  HttpResult& result_;
};

// The request's headers, as curl wants them.
class HeaderList {
 public:
  explicit HeaderList(const std::vector<std::string>& headers) {
    for (const auto& h : headers) add(h.c_str());
    add("Expect:");  // skip the 100-continue round trip
  }
  ~HeaderList() { curl_slist_free_all(list_); }
  HeaderList(const HeaderList&) = delete;
  curl_slist* get() const { return list_; }

 private:
  void add(const char* header) { list_ = curl_slist_append(list_, header); }
  curl_slist* list_ = nullptr;
};

// On a server reached by `serane ssh`, requests for the relay's address go through its socket.
void route_through_relay(CURL* curl, const std::string& url) {
  if (!relayed() || !url.starts_with(kRelayOrigin)) return;
  curl_easy_setopt(curl, CURLOPT_UNIX_SOCKET_PATH, relay_socket().c_str());
  curl_easy_setopt(curl, CURLOPT_PROXY, "");  // the server's own proxy has no part in this
}

void set_body(CURL* curl, const std::string& body) {
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
}

void set_limits(CURL* curl, long timeout_ms) {
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, kConnectSeconds);
  if (timeout_ms > 0) {
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    return;
  }
  // The API sends pings on long streams; treat 5 silent minutes as dead.
  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, kQuietSeconds);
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
  // Only ask for encodings this libcurl can decode. curl decodes them as they arrive, so streaming still works.
  const int features = curl_version_info(CURLVERSION_NOW)->features;
  const bool gzip = features & CURL_VERSION_LIBZ, br = features & CURL_VERSION_BROTLI;
  if (gzip || br) curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, gzip && br ? "gzip, br" : gzip ? "gzip" : "br");
  // 2TLS falls back to HTTP/1.1 for plain HTTP and for servers that don't agree on h2.
  if (features & CURL_VERSION_HTTP2) curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
}

// "https://host:port" of a URL, or "" if it doesn't look like one.
std::string server_of(const std::string& url) {
  const size_t scheme = url.find("://");
  return scheme == std::string::npos ? "" : url.substr(0, url.find_first_of("/?#", scheme + 3));
}

// curl drops connections idle for about two minutes, and servers may sooner.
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
  const HeaderList list(headers);
  route_through_relay(curl_, url);
  curl_easy_setopt(curl_, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl_, CURLOPT_HTTPHEADER, list.get());
  if (body) set_body(curl_, *body);
  Exchange exchange(curl_, on_data, cancel, cancel_too, res);
  exchange.listen();
  set_limits(curl_, timeout_ms);

  const CURLcode rc = curl_easy_perform(curl_);
  curl_easy_getinfo(curl_, CURLINFO_RESPONSE_CODE, &res.status);
  res.aborted = rc == CURLE_ABORTED_BY_CALLBACK;
  if (rc != CURLE_OK && !res.aborted) res.error = curl_easy_strerror(rc);
  finished(rc == CURLE_OK ? server_of(url) : "");  // after a failure, connect again
  return res;
}

void HttpClient::finished(std::string server) {
  std::lock_guard<std::mutex> g(mu_);
  server_ = std::move(server);
  used_ = std::chrono::steady_clock::now();
  busy_ = false;
}

void SseParser::feed(std::string_view chunk) {
  buf_.append(chunk);
  size_t start = 0;
  for (size_t nl; (nl = buf_.find('\n', start)) != std::string::npos; start = nl + 1) {
    std::string_view l(buf_.data() + start, nl - start);
    if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
    line(l);
  }
  buf_.erase(0, start);
}

// The lines of one event, then a blank one to end it.
void SseParser::line(std::string_view l) {
  if (l.empty()) return dispatch();
  if (l.front() == ':') return;  // a comment
  const size_t colon = l.find(':');
  const std::string_view name = l.substr(0, colon);
  std::string_view value = colon == std::string_view::npos ? std::string_view() : l.substr(colon + 1);
  if (value.starts_with(' ')) value.remove_prefix(1);
  if (name == "event") event_.assign(value);
  else if (name == "data") add_data(value);
}

void SseParser::add_data(std::string_view value) {
  if (has_data_) data_.push_back('\n');
  data_.append(value);
  has_data_ = true;
}

void SseParser::dispatch() {
  if (has_data_ || !event_.empty()) handler_(event_, data_);
  event_.clear();
  data_.clear();
  has_data_ = false;
}

}  // namespace ax
