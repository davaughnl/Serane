// Agent Client Protocol (agentclientprotocol.com), protocol version 1.
//   run_acp_agent:  `serane acp` — Serane as an agent inside Zed, serane or any ACP client.
//   run_acp_client: `serane -a <agent>` — Serane's terminal UI driving another ACP agent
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

std::vector<AcpAgentSpec> acp_agents();  // built-ins + ~/.serane/agents.json + ~/.gx/agents.json
const AcpAgentSpec* find_acp_agent(const std::vector<AcpAgentSpec>& agents, const std::string& id);
// How to start it here: the first of its launches whose program exists, or null.
const std::vector<std::string>* acp_launch(const AcpAgentSpec& agent);
// Whether the user has it. An adapter that npx would fetch only counts if the agent's own CLI is installed.
bool acp_agent_installed(const AcpAgentSpec& agent);
// What serane tells an agent about itself. `interactive`: it serves files and can run sign-ins in a terminal.
json::Value acp_initialize_params(bool interactive);
int run_acp_client(const std::string& agent_id, const Config& cfg, const std::string& prompt,
                   const std::vector<McpServerConfig>& mcp_servers);

}  // namespace ax
