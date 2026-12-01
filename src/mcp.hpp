// MCP client: config, stdio + Streamable HTTP transports, tool bridging.
#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "json.hpp"
#include "rpc.hpp"
#include "tools.hpp"

namespace ax {

struct McpServerConfig {
  std::string name;
  std::string type = "stdio";  // stdio | http
  std::string command;
  std::vector<std::string> args;
  EnvList env;
  std::string cwd;
  std::string url;
  EnvList headers;
  std::string source;  // file it came from
};

struct McpConfigFile {
  std::string path;
  bool project = false;  // project files need the user's trust before they run anything
  std::vector<McpServerConfig> servers;
};

// Reads ~/.ax/mcp.json and <cwd>/.mcp.json ({"mcpServers": {...}} or {"servers": {...}}).
std::vector<McpConfigFile> load_mcp_config(const std::string& cwd, std::vector<std::string>& warnings);
// Parses one config text (exposed for tests and ACP-provided servers).
std::vector<McpServerConfig> parse_mcp_config(const std::string& text, const std::string& source,
                                              std::string& error);

bool project_trusted(const std::string& cwd);
void trust_project(const std::string& cwd);

struct McpTool {
  std::string server;
  std::string name;      // name on the server
  std::string api_name;  // mcp__server__tool, sanitized for the Messages API
  std::string description;
  json::Value input_schema;
  bool read_only = false;
};

class McpClient {
 public:
  explicit McpClient(McpServerConfig cfg);
  ~McpClient();

  // cancel must outlive the client.
  bool connect(const std::string& cwd, std::string& error, const std::atomic<bool>* cancel = nullptr);
  ToolResult call(const std::string& tool, const json::Value& args, const std::atomic<bool>& cancel);

  const McpServerConfig& config() const { return cfg_; }
  const std::vector<McpTool>& tools() const { return tools_; }
  const std::string& protocol() const { return version_; }
  std::string stderr_tail() const;

 private:
  struct Impl;
  RpcPeer::Reply request(const std::string& method, json::Value params, int timeout_ms,
                         const std::atomic<bool>* cancel);
  void notify(const std::string& method, json::Value params, const std::atomic<bool>* cancel);
  bool list_tools(std::string& error, const std::atomic<bool>* cancel);

  McpServerConfig cfg_;
  std::unique_ptr<Impl> impl_;
  std::string version_;
  bool modern_ = false;
  std::vector<McpTool> tools_;
  std::string cwd_;
};

class McpManager {
 public:
  ~McpManager();
  // Connects every server in parallel on background threads.
  void start(std::vector<McpServerConfig> servers, const std::string& cwd);
  // Waits until every server has connected or failed (each has its own timeout).
  // Returns false if cancelled first; they keep connecting. Idempotent.
  bool wait_ready(const std::atomic<bool>* cancel = nullptr);
  std::vector<std::string> failures() const;  // one line for each server that failed

  json::Array tool_definitions();  // Messages API tool objects; call wait_ready() first
  bool has_tool(const std::string& api_name) const;
  const McpTool* find(const std::string& api_name) const;
  ToolResult call(const std::string& api_name, const json::Value& input, const std::atomic<bool>& cancel);
  std::vector<std::string> status_lines() const;
  bool empty() const { return servers_.empty(); }

 private:
  struct Entry {
    std::unique_ptr<McpClient> client;
    std::atomic<bool> ok{false}, done{false};
    std::string error;  // valid once done
  };
  std::vector<std::unique_ptr<Entry>> servers_;
  std::vector<std::thread> threads_;
  bool ready_ = false;
  std::atomic<bool> stop_{false};
};

}  // namespace ax
