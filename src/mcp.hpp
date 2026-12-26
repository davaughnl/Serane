// MCP client: config, stdio + Streamable HTTP transports, tool bridging.
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "json.hpp"
#include "rpc.hpp"
#include "tools.hpp"

namespace ax {

struct McpServerConfig {
  std::string name;
  std::string id;              // unique among the servers, for its tools' names; see mcp_server_id()
  std::string type = "stdio";  // stdio | http
  std::string command;
  std::vector<std::string> args;
  EnvList env;
  std::string cwd;
  std::string url;
  EnvList headers;
  std::string source;  // file it came from
  bool plugin = false;  // a plugin brought it
  std::string entry;    // its JSON in that file, before ${VAR}s are filled in
};

struct McpConfigFile {
  std::string path;
  bool project = false;  // project files need the user's trust before they run anything
  std::vector<McpServerConfig> servers;
};

// Reads ~/.serane/mcp.json and <cwd>/.mcp.json ({"mcpServers": {...}} or {"servers": {...}}).
std::vector<McpConfigFile> load_mcp_config(const std::string& cwd, std::vector<std::string>& warnings);
// Parses one config text (exposed for tests and ACP-provided servers).
std::vector<McpServerConfig> parse_mcp_config(const std::string& text, const std::string& source,
                                              std::string& error);

// Trusting a folder for its MCP servers also covers anything else. Trust given for one `kind` of file, such as
// "team", covers only that: its question said nothing about servers, which run commands.
std::string serane_dir();
bool project_trusted(const std::string& cwd, const std::string& kind = "");
void trust_project(const std::string& cwd, const std::string& kind = "");

// A name that can be part of a tool's. It never has "__" in it or "_" at either end, so
// mcp__<id>__<tool> can't mean the tools of two servers.
std::string mcp_server_id(const std::string& name);
// The id it goes by when an earlier server took that one.
std::string mcp_other_id(const std::string& name);

struct McpTool {
  std::string server;
  std::string name;      // name on the server
  std::string api_name;  // mcp__<server id>__<tool>, unique, with only characters that APIs allow
  std::string description;
  json::Value input_schema;
  bool read_only = false;
};

// Answers a request of a plugin's server that isn't part of MCP. False if there is no such method.
using PluginRequests = std::function<bool(const std::string& method, json::Value& result)>;

class McpClient {
 public:
  explicit McpClient(McpServerConfig cfg, PluginRequests requests = {});
  ~McpClient();

  // cancel must outlive the client.
  bool connect(const std::string& cwd, std::string& error, const std::atomic<bool>* cancel = nullptr);
  // `raw`, if given, gets the result as the server sent it, or null if there wasn't one.
  ToolResult call(const std::string& tool, const json::Value& args, const std::atomic<bool>& cancel,
                  json::Value* raw = nullptr);

  const McpServerConfig& config() const { return cfg_; }
  const std::vector<McpTool>& tools() const { return tools_; }
  const std::string& protocol() const { return version_; }
  std::string stderr_tail() const;

  RpcPeer::Reply request(const std::string& method, json::Value params, int timeout_ms,
                         const std::atomic<bool>* cancel);

 private:
  struct Impl;
  bool start_stdio(const std::string& cwd, std::string& error);
  bool handshake(std::string& error, const std::atomic<bool>* cancel);
  bool discover(const std::atomic<bool>* cancel);
  bool initialize(std::string& error, const std::atomic<bool>* cancel);
  std::string with_tail(std::string error, const char* separator) const;
  bool list_tools(std::string& error, const std::atomic<bool>* cancel);
  std::vector<std::string> http_headers(const std::string& version) const;
  // `expired` is set if the server no longer knows the session the request named.
  RpcPeer::Reply http_request(const std::string& method, const json::Value& params, int timeout_ms,
                              const std::atomic<bool>* cancel, bool& expired);
  void notify(const std::string& method, const std::atomic<bool>* cancel);

  McpServerConfig cfg_;
  std::unique_ptr<Impl> impl_;
  std::string version_;
  bool modern_ = false;
  std::vector<McpTool> tools_;
  PluginRequests requests_;
};

struct McpServerView {
  enum State { Connecting, Ready, Failed } state = Connecting;
  std::string id, name;
  const std::vector<McpTool>* tools = nullptr;  // if it is ready; it doesn't change after that
};

class McpManager {
 public:
  ~McpManager();
  // Connects every server in parallel on background threads.
  void start(std::vector<McpServerConfig> servers, const std::string& cwd);
  // Waits until every server has connected or failed (each has its own timeout).
  // Returns false if cancelled first; they keep connecting. Idempotent.
  bool wait_ready(const std::atomic<bool>* cancel = nullptr);
  // Waits until `stop` returns true or every server has connected or failed: or only `server`, if
  // it is the id or name of one. Returns whether they have.
  bool wait(const std::function<bool()>& stop, const std::string& server = "");
  size_t finished();  // how many have connected or failed
  std::vector<McpServerView> view() const;
  std::vector<std::string> failures() const;  // one line for each server that failed

  json::Array tool_definitions();  // Messages API tool objects; call wait_ready() first
  bool has_tool(const std::string& api_name) const;
  const McpTool* find(const std::string& api_name) const;
  ToolResult call(const std::string& api_name, const json::Value& input, const std::atomic<bool>& cancel,
                  json::Value* raw = nullptr);
  // Sends one server a request that isn't part of MCP, once it has connected. `source` is the file that must have
  // defined it, so another server with the same name can't answer. Any thread.
  RpcPeer::Reply ask(const std::string& server, const std::string& source, const std::string& method, json::Value params,
                     int timeout_ms, const std::atomic<bool>* cancel);
  // Answers what plugins' servers ask, on their connections' threads; {} stops that. Other servers can't ask.
  void serve_plugins(PluginRequests requests);
  std::vector<std::string> status_lines() const;
  bool empty() const { return servers_.empty(); }

 private:
  struct Entry {
    std::unique_ptr<McpClient> client;
    std::atomic<bool> ok{false}, done{false};
    std::string error;  // valid once done
  };
  void launch(McpServerConfig cfg, const std::string& cwd);  // connects it on a thread of its own
  void join_finished();  // without waiting for servers that are still connecting
  // The ready server that has the tool, and the tool; nulls if none does.
  std::pair<McpClient*, const McpTool*> locate(const std::string& api_name) const;

  std::mutex requests_mu_;
  PluginRequests requests_;
  std::vector<std::unique_ptr<Entry>> servers_;
  std::vector<std::thread> threads_;  // one for each server, in the same order, until wait_ready()
  bool ready_ = false;
  std::atomic<bool> stop_{false};
};

}  // namespace ax
