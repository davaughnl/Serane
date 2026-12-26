// The ACP agents serane can start: built-in ones, and the user's from agents.json.
#include <cstdio>
#include <cstdlib>

#include "acp.hpp"
#include "file_io.hpp"

namespace ax {
namespace {

using json::Object;
using json::Value;

// The agent an entry of agents.json describes.
AcpAgentSpec user_agent(const std::string& id, const std::string& command, const Value& entry) {
  const std::string &label = entry["label"].as_str(), &hint = entry["installHint"].as_str();
  AcpAgentSpec spec{id, label.empty() ? id : label, {{command}}, {}, hint.empty() ? "couldn't find `" + command + "`" : hint};
  for (const Value& arg : entry["args"].items()) spec.launches[0].push_back(arg.as_str());
  for (const auto& [name, value] : entry["env"].members()) spec.env.emplace_back(name, value.as_str());
  return spec;
}

// A user's entry replaces the agent of the same id; a disabled or commandless one just removes it.
void add_user_agents(std::vector<AcpAgentSpec>& agents, const std::string& path) {
  const std::string text = read_text_or_empty(path);
  if (text.empty()) return;
  Value root;
  if (!json::try_parse(text, root)) {
    std::fprintf(stderr, "serane: %s: invalid JSON\n", path.c_str());
    return;
  }
  const Value* map = root.find("agents");
  for (const auto& entry_of : (map ? *map : root).members()) {
    const std::string& id = entry_of.first;
    const Value& entry = entry_of.second;
    if (!entry.is_object()) continue;
    std::erase_if(agents, [&](const AcpAgentSpec& agent) { return agent.id == id; });
    const std::string& command = entry["command"].as_str();
    if (!entry["disabled"].as_bool(false) && !command.empty()) agents.push_back(user_agent(id, command, entry));
  }
}

}  // namespace

std::vector<AcpAgentSpec> acp_agents() {
  std::vector<AcpAgentSpec> agents = {
      {"claude", "Claude Code", {{"claude-agent-acp"}, {"npx", "-y", "@agentclientprotocol/claude-agent-acp"}}, {},
       "needs Node.js and a Claude login: npm i -g @agentclientprotocol/claude-agent-acp"},
      {"codex", "Codex", {{"codex-acp"}, {"npx", "-y", "@agentclientprotocol/codex-acp"}}, {},
       "needs Node.js and a ChatGPT login: npm i -g @agentclientprotocol/codex-acp"},
      {"gemini", "Gemini CLI", {{"gemini", "--acp"}, {"npx", "-y", "@google/gemini-cli", "--acp"}}, {},
       "needs Node.js: npm i -g @google/gemini-cli"},
      {"fx", "fx", {{"~/.local/bin/fx", "acp"}, {"fx", "acp"}}, {}, "install fx from fx.sh"},
      {"opencode", "OpenCode", {{"~/.opencode/bin/opencode", "acp"}, {"opencode", "acp"}}, {}, "install it from opencode.ai"},
      {"grok", "Grok", {{"~/.grok/bin/grok", "agent", "stdio"}, {"grok", "agent", "stdio"}}, {},
       "install the Grok CLI from x.ai, then run grok login"},
  };
  // Point the adapters at the user's own CLIs when they are installed.
  if (const std::string cli = which("claude"); !cli.empty()) agents[0].env.emplace_back("CLAUDE_CODE_EXECUTABLE", cli);
  if (const std::string cli = which("codex"); !cli.empty()) agents[1].env.emplace_back("CODEX_PATH", cli);
  if (const char* home = std::getenv("HOME"))
    for (const char* file : {"/.gx/agents.json", "/.serane/agents.json"}) add_user_agents(agents, home + std::string(file));
  return agents;
}

const AcpAgentSpec* find_acp_agent(const std::vector<AcpAgentSpec>& agents, const std::string& id) {
  for (const AcpAgentSpec& agent : agents)
    if (agent.id == id) return &agent;
  return nullptr;
}

const std::vector<std::string>* acp_launch(const AcpAgentSpec& agent) {
  for (const auto& launch : agent.launches)
    if (!which(launch[0]).empty()) return &launch;
  return nullptr;
}

bool acp_agent_installed(const AcpAgentSpec& agent) {
  const auto* launch = acp_launch(agent);
  return launch && ((*launch)[0] != "npx" || !which(agent.id).empty());
}

Value acp_initialize_params(bool interactive) {
  const Object fs{{"readTextFile", interactive}, {"writeTextFile", interactive}};
  return Object{{"protocolVersion", 1},
                {"clientCapabilities", Object{{"fs", fs}, {"terminal", false}, {"auth", Object{{"terminal", interactive}}}}},
                {"clientInfo", Object{{"name", "serane"}, {"title", "serane"}, {"version", SERANE_VERSION}}}};
}

}  // namespace ax
