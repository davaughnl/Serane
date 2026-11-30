// The agent loop: stream a response, run requested tools, repeat.
// Output and approvals go through a Frontend (terminal UI or ACP).
#pragma once

#include <atomic>
#include <set>
#include <string>
#include <string_view>

#include "feedback.hpp"
#include "http.hpp"
#include "json.hpp"
#include "stream.hpp"
#include "tools.hpp"

namespace ax {

class McpManager;

extern std::atomic<bool> g_cancel;  // set by SIGINT in terminal modes

struct Config {
  std::string model = "claude-opus-5-5";
  std::string effort = "high";
  int max_tokens = 64000;
  bool yolo = false;           // skip approval prompts
  bool show_thinking = true;   // request summarized thinking
  bool fallbacks = true;       // server-side refusal fallbacks
  bool auto_compact = true;    // server-side compaction when the context gets large
  bool feedback = true;        // syntax checks, change reports, stale/repeat notes on tool results
  bool color = true;
  std::string cwd;             // working directory for tools (defaults to the process cwd)
  std::string base_url = "https://api.anthropic.com";
  std::string api_key;         // x-api-key
  std::string auth_token;      // Authorization: Bearer (OAuth)
};

struct TurnStats {
  Usage usage;
  double seconds = 0;
  std::string stop_reason;  // end_turn | max_tokens | refusal | cancelled | error
};

class Frontend {
 public:
  enum class Approval { Allow, AllowAlways, Deny };
  enum class Level { Info, Warn, Error };
  virtual ~Frontend() = default;

  virtual void block_start(const std::string& type) { (void)type; }
  virtual void text_delta(std::string_view text) { (void)text; }
  virtual void thinking_delta(std::string_view text) { (void)text; }
  virtual void block_stop(const json::Value& block) { (void)block; }

  virtual void tool_start(const std::string& id, const std::string& name, const json::Value& input) {
    (void)id, (void)name, (void)input;
  }
  virtual Approval approve(const std::string& id, const std::string& name, const json::Value& input,
                           std::string& feedback) = 0;
  virtual void tool_running(const std::string& id) { (void)id; }
  virtual void tool_end(const std::string& id, const std::string& name, const json::Value& input,
                        const ToolResult& result) {
    (void)id, (void)name, (void)input, (void)result;
  }

  virtual void notice(Level level, const std::string& message) { (void)level, (void)message; }
  virtual void turn_end(const TurnStats& stats) { (void)stats; }
};

class Agent {
 public:
  // mcp may be null; it is not owned. cancel is polled during streams and tools.
  Agent(Config cfg, Frontend* frontend, McpManager* mcp, std::atomic<bool>* cancel);

  // Runs one user turn to completion (possibly many API calls). Returns the stop reason.
  std::string run_turn(const std::string& text);
  std::string run_turn(json::Array user_content);
  void clear();
  // Summarizes the conversation now (on-demand compaction). Returns false on failure.
  bool compact();

  Config& config() { return cfg_; }
  const Usage& totals() const { return totals_; }
  int64_t context_tokens() const { return context_tokens_; }

 private:
  bool request(StreamAccumulator& acc, bool compact_now = false);  // with retries; false on failure
  std::string build_body(bool compact_now);
  bool needs_approval(const std::string& name, const json::Value& input) const;
  bool fallbacks() const;
  ToolResult execute(const std::string& name, const json::Value& input);

  Config cfg_;
  Frontend* fe_;
  McpManager* mcp_;
  std::atomic<bool>* cancel_;
  HttpClient http_;
  json::Value system_;
  json::Value tools_;  // frozen at the first request so the prompt cache holds
  bool tools_ready_ = false;
  json::Array messages_;
  std::set<std::string> always_allow_;
  Usage totals_;
  int64_t context_tokens_ = 0;
  bool on_demand_used_ = false;  // history carries an on-demand compaction block
  Feedback feedback_;
};

}  // namespace ax
