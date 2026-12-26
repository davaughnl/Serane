// The Responses API over one WebSocket that stays open for the session (OpenAI's "WebSocket mode"). Each request
// is a response.create message; when the conversation only grew since the last reply on this connection, it
// sends just the new input items with previous_response_id, so the server continues from the state it already
// holds instead of reading the whole history again. Any mismatch, reconnect or lost state sends the whole input,
// as over HTTP. A server that refuses the upgrade gets HTTP for good; a connection that fails or times out gets
// HTTP for a few minutes, then a new WebSocket. A temporary refusal (401, 403, 408, 429, 5xx) sends just that
// request over HTTP. ChatGPT's sticky-routing token (x-codex-turn-state) is sent back on every request
// of the turn it came from, so a turn stays on the server that holds its state.
#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "http.hpp"
#include "json.hpp"
#include "websocket.hpp"

namespace ax {

class ResponsesSocket {
 public:
  using EventHandler = std::function<void(std::string_view type, std::string_view data)>;

  // Sends `body`, a Responses request as it would be POSTed to `url`, and passes each server event to on_event
  // until the response ends. The result reads like HttpClient's: status 200 once the response streamed, or the
  // status and body of an error the server reported, or a network error.
  HttpResult stream(const std::string& url, const std::vector<std::string>& headers, const json::Value& body,
                    const EventHandler& on_event, const std::atomic<bool>& cancel, const std::atomic<bool>* cancel_too);
  // Send over HTTP for now: the server refused WebSocket requests, or a recent attempt failed.
  bool unsupported() const;
  // The last stream() sent nothing, because no connection could be opened: send this request over HTTP.
  bool fell_back() const { return fell_back_; }
  // Whether the last request continued from the previous reply rather than sending the whole input.
  bool last_was_incremental() const { return incremental_; }
  void reset();

 private:
  // One stream() call: what was asked, and the answer as it builds up.
  struct Exchange;

  // Opens a connection to `url` unless a usable one is open. False leaves the reason in the exchange.
  bool connect(const std::string& url, const std::vector<std::string>& headers, Exchange& x);
  // Sends the request, continuing the previous reply when it can. A write that fails ends the connection.
  bool send(Exchange& x);
  // Reads server events until the response ends.
  void relay(Exchange& x);
  // Handles one event; true when the exchange is over.
  bool take(Exchange& x, const std::string& text);
  bool refused(Exchange& x, const json::Value& event);  // an error event before the reply; true when over

  // The input items to send after the previous reply, or false if this request can't continue from it.
  bool continuation(const json::Array& input, const std::string& settings, json::Array& rest) const;
  // Remembers a failed attempt: HTTP for good after a refused upgrade, for a while after a failed connection.
  void fall_back(const HttpResult& result, bool reached);

  // The last reply that completed on this connection: its id, and what it was asked (the body without its
  // input, and the input items).
  struct Previous {
    std::string id, settings;
    std::vector<std::string> input;
  };

  WebSocket ws_;
  std::string url_;
  Previous previous_;
  std::string turn_state_;  // the server's sticky-routing token for the current turn
  std::chrono::steady_clock::time_point retry_at_{};  // until then, failed recently: HTTP
  bool unsupported_ = false;
  bool fell_back_ = false;
  bool incremental_ = false;
};

}  // namespace ax
