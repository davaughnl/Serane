// Agent Client Protocol (agentclientprotocol.com), protocol version 1.
//   run_acp_agent:  `ax acp` — ax as an agent inside Zed, pikachu or any ACP client.
//   run_acp_client: `ax -a <agent>` — ax's terminal UI driving another ACP agent
//                   (Claude Code, Codex, Gemini CLI, fx, opencode...).
#pragma once

#include <string>
#include <vector>

#include "agent.hpp"
#include "mcp.hpp"

namespace ax {

int run_acp_agent(Config base, const std::string& provider, const std::string& model);

struct AcpAgentSpec {
  std::string id, label;
  std::vector<std::vector<std::string>> launches;  // candidate argv lists, first found wins
  EnvList env;
  std::string install_hint;
};

std::vector<AcpAgentSpec> acp_agents();  // built-ins + ~/.pikachu/agents.json + ~/.gx/agents.json
int run_acp_client(const std::string& agent_id, const Config& cfg, const std::string& prompt,
                   const std::vector<McpServerConfig>& mcp_servers);

}  // namespace ax
