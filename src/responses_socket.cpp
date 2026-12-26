#include "responses_socket.hpp"

#include <cctype>
#include <chrono>
#include <cstdlib>

namespace ax {

namespace {

using json::Array;
using json::Object;
using json::Value;

// OpenAI closes a connection after 60 minutes; start a new one before that, between requests.
constexpr auto kMaxAge = std::chrono::minutes(55);
// As for HTTP: a request that has gone quiet for this long has failed.
constexpr long kQuietMs = 300000;
// After a failed attempt, HTTP for this long before trying a new WebSocket (as Codex does).
constexpr auto kFallbackCooldown = std::chrono::minutes(5);
// ChatGPT's sticky-routing token: it comes with a turn's first response and goes back on the rest of the turn.
constexpr const char* kTurnStateHeader = "x-codex-turn-state";

// A user's own message, rather than a tool result: the request starts a new turn.
bool starts_turn(const Array& input) {
  if (input.empty()) return false;
  const Value& last = input.back();
  return last["type"].as_str() == "message" && last["role"].as_str() == "user";
}

// The turn-state token among headers given as a JSON object, or "".
std::string turn_state_in(const Value& headers) {
  for (const auto& [k, v] : headers.members()) {
    std::string name = k;
    for (char& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (name == kTurnStateHeader && v.is_string()) return v.as_str();
  }
  return "";
}

// What the model wrote in a reply, as the history sends it back: the server already holds its own copy.
bool reply_item(const Value& item) {
  const std::string& type = item["type"].as_str();
  if (type == "reasoning" || type == "function_call" || type == "custom_tool_call") return true;
  return (type == "message" || type.empty()) && item["role"].as_str() == "assistant";
}

// The request without its input: model, instructions, tools and options must match to continue a reply.
std::string settings_of(const Value& body) {
  Object rest;
  for (const auto& [k, v] : body.members())
    if (k != "input") rest.emplace_back(k, v);
  return Value(std::move(rest)).dump();
}

// An upgrade refused for a reason that says nothing about WebSocket support itself, so HTTP may fail the same way.
bool transient(const HttpResult& r) {
  return r.status == 401 || r.status == 403 || r.status == 408 || r.status == 429 || r.status >= 500;
}

// The request as a WebSocket message. With `rest`, it continues the reply `previous` and sends only those items.
std::string create_message(const Value& body, const Array* rest, const std::string& previous,
                           const std::string& turn_state) {
  Object m{{"type", "response.create"}};
  for (const auto& [k, v] : body.members()) m.emplace_back(k, k == "input" && rest ? Value(*rest) : v);
  if (rest) m.emplace_back("previous_response_id", previous);
  if (!turn_state.empty()) m.emplace_back("client_metadata", Value(Object{{kTurnStateHeader, turn_state}}));
  return Value(std::move(m)).dump();
}

// An error event carrying a status is put into the result as the same error over HTTP would be.
void report_as_http(const Value& event, HttpResult& result) {
  result.status = static_cast<long>(event["status"].as_num());
  result.error_body = Value(Object{{"error", event["error"]}}).dump();
  for (const auto& [k, v] : event["headers"].members())
    if (v.is_string()) result.headers.emplace_back(k, v.as_str());
  if (const std::string after = result.header("retry-after"); !after.empty())
    result.retry_after = std::atof(after.c_str());
}

std::vector<std::string> dumped(const Array& items) {
  std::vector<std::string> out;
  for (const Value& item : items) out.push_back(item.dump());
  return out;
}

}  // namespace

bool ResponsesSocket::unsupported() const {
  return unsupported_ || std::chrono::steady_clock::now() < retry_at_;
}

void ResponsesSocket::fall_back(const HttpResult& result, bool reached) {
  // The server answered the upgrade, and not with a temporary error: it doesn't take WebSocket requests here, so
  // asking again would only cost a round trip. A connection that failed or timed out may work later.
  if (reached && result.status >= 200) unsupported_ = true;
  else retry_at_ = std::chrono::steady_clock::now() + kFallbackCooldown;
}

void ResponsesSocket::reset() {
  ws_.close();
  last_id_.clear();
  last_settings_.clear();
  last_input_.clear();
}

bool ResponsesSocket::continuation(const Array& input, const std::string& settings, Array& rest) const {
  if (last_id_.empty() || settings != last_settings_ || input.size() <= last_input_.size()) return false;
  for (size_t i = 0; i < last_input_.size(); ++i)
    if (input[i].dump() != last_input_[i]) return false;
  size_t from = last_input_.size();
  while (from < input.size() && reply_item(input[from])) ++from;
  if (from == input.size()) return false;  // nothing new to answer
  rest.assign(input.begin() + static_cast<std::ptrdiff_t>(from), input.end());
  return true;
}

HttpResult ResponsesSocket::stream(const std::string& url, const std::vector<std::string>& headers, const Value& body,
                                   const EventHandler& on_event, const std::atomic<bool>& cancel,
                                   const std::atomic<bool>* cancel_too) {
  HttpResult result;
  incremental_ = false;
  fell_back_ = false;
  if (starts_turn(body["input"].items())) turn_state_.clear();  // a new turn gets its own token
  if (ws_.is_open() && (url != url_ || ws_.age() > kMaxAge)) reset();
  if (!ws_.is_open()) {
    reset();
    url_ = url;
    if (!ws_.open(websocket_url(url), headers, cancel, result)) {
      if (result.aborted) return result;
      // The server answered, but not as a WebSocket server would; or it couldn't be reached. This request goes
      // over HTTP, which reports and retries a network error like any other.
      if (!transient(result)) fall_back(result, ws_.reached());
      fell_back_ = true;
      return result;
    }
    if (const std::string token = result.header(kTurnStateHeader); !token.empty()) turn_state_ = token;
    result = {};
  }

  const std::string settings = settings_of(body);
  const Array& input = body["input"].items();
  Array rest;
  incremental_ = continuation(input, settings, rest);
  // A write that fails ends the connection.
  const auto send = [&] {
    const Array* items = incremental_ ? &rest : nullptr;
    if (ws_.send_text(create_message(body, items, last_id_, turn_state_), result.error)) return true;
    reset();
    return false;
  };
  if (!send()) return result;
  last_id_.clear();  // until this reply completes

  for (;;) {
    std::string text, error;
    bool aborted = false;
    if (!ws_.receive(text, cancel, cancel_too, kQuietMs, error, aborted)) {
      reset();  // a reply cut off mid-stream leaves the connection in an unknown state
      result.aborted = aborted;
      if (!aborted) result.error = error;
      return result;
    }
    Value ev;
    if (!json::try_parse(text, ev) || !ev.is_object()) {
      on_event("", text);  // the accumulator reports it as malformed
      continue;
    }
    const std::string& type = ev["type"].as_str();
    if (type == "error" && ev["status"].is_number()) {
      // Before a reply starts, a request-level error: report it as HTTP would, so it's retried the same way.
      const std::string& code = ev["error"]["code"].as_str();
      if (incremental_ && code == "previous_response_not_found") {
        incremental_ = false;  // the server lost that reply: send everything
        if (!send()) return result;
        continue;
      }
      report_as_http(ev, result);
      if (code == "websocket_connection_limit_reached") reset();
      return result;
    }
    // The turn's first response carries the token, among response headers sent as an event.
    if ((type == "codex.response.metadata" || type == "response.metadata") && turn_state_.empty())
      turn_state_ = turn_state_in(ev["headers"]);
    result.status = 200;
    on_event(type, text);
    if (type == "response.completed" || type == "response.incomplete") {
      last_id_ = ev["response"]["id"].as_str();
      last_settings_ = settings;
      last_input_ = dumped(input);
      return result;
    }
    if (type == "response.failed" || type == "error") return result;
  }
}

}  // namespace ax
