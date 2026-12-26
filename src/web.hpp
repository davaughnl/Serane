// Web search and page reading: the web_search and web_fetch tools. A backend does the work; the only one now is Exa's
// hosted server, which needs no key (at a lower rate limit) and takes one from $EXA_API_KEY or /login exa.
#pragma once

#include <atomic>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "json.hpp"
#include "tools.hpp"

namespace ax {

// Everything that is specific to one search service. Another one needs a WebBackend and nothing else.
class WebBackend {
 public:
  virtual ~WebBackend() = default;
  virtual const char* id() const = 0;       // for /login and /logout
  virtual const char* label() const = 0;    // for people
  virtual const char* key_env() const = 0;  // the variable, or saved key, that holds its API key
  // The input has passed web_problem(). `key` is "" if there is none.
  virtual ToolResult search(const json::Value& input, const std::string& key, const std::atomic<bool>& cancel) const = 0;
  virtual ToolResult fetch(const json::Value& input, const std::string& key, const std::atomic<bool>& cancel) const = 0;
  // For the relay (relay.hpp), which passes on a search made on a server: where it goes, with which headers, and
  // whether a body is one of the requests that search() and fetch() make.
  virtual std::string address() const = 0;
  virtual std::vector<std::string> headers(const std::string& key) const = 0;
  virtual bool accepts(const std::string& body) const = 0;
};
const WebBackend& web_backend();
// The backend's key: the environment's, else the saved one, else "".
std::string web_key();

bool is_web_tool(const std::string& name);
json::Array web_tool_definitions();
// Why a call can't be made, or "". Local and private addresses are refused: the service couldn't reach them, and
// would learn of them.
std::string web_problem(const std::string& name, const json::Value& input);
ToolResult run_web_tool(const std::string& name, const json::Value& input, const std::atomic<bool>* cancel);
// What a call is about, on one line.
std::string web_summary(const std::string& name, const json::Value& input);

// The addresses a conversation has been given, by the user or by earlier results. An address the model makes up could
// carry something private to whoever runs that site, so only these are fetched without asking.
class WebLinks {
 public:
  void learn(std::string_view text);
  bool knows(std::string_view url) const;
  bool knows_all(const json::Value& fetch_input) const;

 private:
  std::set<std::string, std::less<>> urls_;
};

// The text of an MCP reply sent as JSON or as server-sent events (exposed for tests).
ToolResult parse_web_reply(const std::string& body);

}  // namespace ax
