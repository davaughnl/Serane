// A minimal WebSocket client (RFC 6455) on a libcurl connection: text messages only, no extensions. It does its
// own upgrade and framing over CURLOPT_CONNECT_ONLY, so it works with any libcurl, including builds without
// curl's WebSocket support, and goes through the same TLS roots and proxies as HttpClient.
#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "http.hpp"

namespace ax {

class WebSocket {
 public:
  WebSocket();
  ~WebSocket();
  WebSocket(const WebSocket&) = delete;
  WebSocket& operator=(const WebSocket&) = delete;

  // Opens ws:// or wss://. On a refused upgrade, the result has the HTTP status and body; on a network failure,
  // its error. True only once the server has switched protocols.
  bool open(const std::string& url, const std::vector<std::string>& headers, const std::atomic<bool>& cancel,
            HttpResult& result);
  void close();
  bool is_open() const { return curl_ != nullptr && open_; }
  // Whether the last open() got a connection to the server, whatever it then answered.
  bool reached() const { return reached_; }
  // How long the connection has been open.
  std::chrono::steady_clock::duration age() const { return std::chrono::steady_clock::now() - opened_; }

  bool send_text(std::string_view text, std::string& error);
  // Waits for the next whole text message. False on close, error, cancel (`aborted`) or quiet_ms of silence.
  bool receive(std::string& message, const std::atomic<bool>& cancel, const std::atomic<bool>* cancel_too,
               long quiet_ms, std::string& error, bool& aborted);

 private:
  bool send_raw(std::string_view data, std::string& error);
  // Reads at least one more byte into in_; false on close, error, cancel or silence.
  bool fill(const std::atomic<bool>& cancel, const std::atomic<bool>* cancel_too, long quiet_ms, std::string& error,
            bool& aborted);
  bool send_frame(int opcode, std::string_view payload, std::string& error);

  void* curl_ = nullptr;
  bool open_ = false;
  bool reached_ = false;
  std::string in_;  // bytes received and not yet parsed
  std::chrono::steady_clock::time_point opened_;
};

// The ws:// or wss:// address for an http:// or https:// one.
std::string websocket_url(const std::string& http_url);

}  // namespace ax
