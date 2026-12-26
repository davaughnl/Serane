// What the agent's source files share (agent*.cpp); not for anything else.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "agent.hpp"
#include "json.hpp"

namespace ax {

class McpManager;

inline bool is_automation(const std::string& name) { return name == "browser" || name == "computer"; }
ToolTraits automation_traits(const std::string& name, const json::Value& input, ApprovalMode mode);
// The exec tool (agent_exec.cpp): whether this agent offers it, and its definition.
bool offers_exec(const Config& cfg);
json::Value exec_tool_definition(const Config& cfg);

namespace agent_detail {

constexpr size_t kMaxListed = 40;  // tool calls named after a turn is removed

// Whether two JSON values are the same, whatever order their keys are in.
bool same(const json::Value& a, const json::Value& b);

}  // namespace agent_detail

// Idle cache warming's thread and what it did (see agent_warming.cpp).
struct Agent::Warmer {
  std::thread thread;
  std::mutex mu;
  std::condition_variable cv;
  bool stop = false;
  std::atomic<bool> cancel{false};
  struct Refresh {
    Usage usage;
    bool ok = false;
    long status = 0;
    size_t bytes = 0;
    int64_t elapsed_ms = 0;
    std::chrono::steady_clock::time_point at;
  };
  // One request that only reads the cache, so that the entry lasts from now.
  static Refresh refresh(HttpClient& http, const std::string& url, const std::vector<std::string>& headers,
                         const std::string& body, const std::atomic<bool>& cancel, bool& aborted);
  std::vector<Refresh> done;
};

}  // namespace ax
