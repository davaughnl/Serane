// Streaming HTTPS POST over libcurl, plus an incremental SSE parser.
// One CURL handle is reused for the whole session so the TLS connection
// stays warm between agent turns.
#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

typedef void CURL;

namespace ax {

struct HttpResult {
  long status = 0;          // HTTP status (0 if no response)
  std::string error;        // transport error, empty on success
  std::string error_body;   // body of a non-2xx response
  double retry_after = -1;  // seconds, from the retry-after header
  bool aborted = false;     // cancelled by the caller
  std::vector<std::pair<std::string, std::string>> headers;  // names lowercased

  std::string header(std::string_view name) const {
    for (const auto& [k, v] : headers)
      if (k == name) return v;
    return "";
  }
};

class HttpClient {
 public:
  HttpClient();
  ~HttpClient();
  HttpClient(const HttpClient&) = delete;
  HttpClient& operator=(const HttpClient&) = delete;

  // Body chunks of a 2xx response go to on_data as they arrive.
  HttpResult post_stream(const std::string& url, const std::vector<std::string>& headers,
                         const std::string& body,
                         const std::function<void(std::string_view)>& on_data,
                         const std::atomic<bool>& cancel,
                         long timeout_ms = 0,   // for the whole request; 0: until it goes quiet for 5 minutes
                         const std::atomic<bool>* cancel_too = nullptr);
  // The whole body of a 2xx reply goes in `body`. Without `form`, a GET; with it, a POST. Redirects aren't followed.
  HttpResult fetch(const std::string& url, std::vector<std::string> headers, const std::string* form, std::string& body,
                   const std::atomic<bool>& cancel, long timeout_ms);

  // Connects to the server of `url` in the background, so that the next request to it doesn't have to wait for
  // that. Sends it a HEAD request for "/" with nothing of the user's in it, as curl only reuses a connection that
  // has been used. Does nothing if there is a connection from the last minute, or a request is running.
  void connect_early(const std::string& url);

 private:
  HttpResult perform(const std::string& url, const std::vector<std::string>& headers, const std::string* body,
                     const std::function<void(std::string_view)>& on_data, const std::atomic<bool>& cancel, long timeout_ms,
                     const std::atomic<bool>* cancel_too = nullptr);
  // Waits for connect_early()'s request, briefly if it's stuck, and keeps others from starting while busy_.
  void begin();
  // Ends a request: `server` is the one still connected to, or "".
  void finished(std::string server);
  CURL* curl_;

  std::mutex mu_;  // for the rest
  bool busy_ = false;
  std::thread early_;
  std::atomic<bool> connecting_{false}, hurry_{false};
  std::string server_;  // that curl_ was last connected to
  std::chrono::steady_clock::time_point used_;  // when it last was
};

class SseParser {
 public:
  using Handler = std::function<void(std::string_view event, std::string_view data)>;
  explicit SseParser(Handler h) : handler_(std::move(h)) {}

  void feed(std::string_view chunk);

 private:
  void line(std::string_view l);
  void add_data(std::string_view value);
  void dispatch();  // the event read so far

  Handler handler_;
  std::string buf_, event_, data_;
  bool has_data_ = false;
};

}  // namespace ax
