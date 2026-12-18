#include "http.hpp"

#include <curl/curl.h>

#include "tls_roots.hpp"

#include <cctype>
#include <cstdlib>
#include <cstring>

namespace ax {

namespace {

struct Ctx {
  CURL* curl;
  const std::function<void(std::string_view)>* on_data;
  const std::atomic<bool>* cancel;
  const std::atomic<bool>* cancel_too;  // may be null
  HttpResult* res;
  const std::function<bool()>* idle;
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
  if (c->cancel->load() || (c->cancel_too && c->cancel_too->load())) return 1;
  if (*c->idle && (*c->idle)()) {
    c->res->error = "provider stream idle: no generation progress for 5 minutes";
    return 1;
  }
  return 0;
}

}  // namespace

HttpClient::HttpClient() : curl_(curl_easy_init()) {}

HttpClient::~HttpClient() {
  if (curl_) curl_easy_cleanup(curl_);
}

HttpResult HttpClient::post_stream(const std::string& url, const std::vector<std::string>& headers,
                                   const std::string& body,
                                   const std::function<void(std::string_view)>& on_data,
                                   const std::atomic<bool>& cancel, long timeout_ms,
                                   const std::atomic<bool>* cancel_too, const std::function<bool()>& idle) {
  return perform(url, headers, &body, on_data, cancel, timeout_ms, cancel_too, idle);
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
                               long timeout_ms, const std::atomic<bool>* cancel_too, const std::function<bool()>& idle) {
  HttpResult res;
  if (!curl_) {
    res.error = "curl_easy_init failed";
    return res;
  }
  curl_easy_reset(curl_);  // keeps the connection cache
  apply_tls_roots(curl_);

  curl_slist* hl = nullptr;
  for (const auto& h : headers) hl = curl_slist_append(hl, h.c_str());
  hl = curl_slist_append(hl, "Expect:");  // skip the 100-continue round trip

  Ctx ctx{curl_, &on_data, &cancel, cancel_too, &res, &idle};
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
  curl_easy_setopt(curl_, CURLOPT_NOPROGRESS, 0L);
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
  curl_easy_setopt(curl_, CURLOPT_TCP_KEEPALIVE, 1L);
  curl_easy_setopt(curl_, CURLOPT_TCP_NODELAY, 1L);
  curl_easy_setopt(curl_, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl_, CURLOPT_USERAGENT, "pikachu/" PIKACHU_VERSION);

  CURLcode rc = curl_easy_perform(curl_);
  long status = 0;
  curl_easy_getinfo(curl_, CURLINFO_RESPONSE_CODE, &status);
  if (status) res.status = status;
  if (rc == CURLE_ABORTED_BY_CALLBACK) {
    res.aborted = res.error.empty();
  } else if (rc != CURLE_OK) {
    res.error = curl_easy_strerror(rc);
  }
  curl_slist_free_all(hl);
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
