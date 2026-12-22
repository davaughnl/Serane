// The ACP agents pikachu can start: built-in ones, and the user's from agents.json.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "acp.hpp"

namespace ax {
namespace {

using json::Object;
using json::Value;

std::string read_text(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  if (!f) return "";
  std::ostringstream ss;
  ss << f.rdbuf();
  return std::move(ss).str();
}

void add_user_agents(std::vector<AcpAgentSpec>& out, const std::string& path) {
  std::string text = read_text(path);
  if (text.empty()) return;
  Value v;
  if (!json::try_parse(text, v)) {
    std::fprintf(stderr, "pikachu: %s: invalid JSON\n", path.c_str());
    return;
  }
  const Value* map = v.find("agents");
  if (!map) map = &v;
  for (const auto& [id, a] : map->members()) {
    if (!a.is_object()) continue;
    for (size_t i = 0; i < out.size(); ++i)
      if (out[i].id == id) out.erase(out.begin() + static_cast<long>(i));
    if (a["disabled"].as_bool(false) || a["command"].as_str().empty()) continue;
    AcpAgentSpec s;
    s.id = id;
    s.label = a["label"].as_str().empty() ? id : a["label"].as_str();
    std::vector<std::string> argv{a["command"].as_str()};
    for (const Value& x : a["args"].items()) argv.push_back(x.as_str());
    s.launches.push_back(std::move(argv));
    for (const auto& [k, ev] : a["env"].members()) s.env.emplace_back(k, ev.as_str());
    s.install_hint = a["installHint"].as_str().empty() ? "couldn't find `" + a["command"].as_str() + "`"
                                                        : a["installHint"].as_str();
    out.push_back(std::move(s));
  }
}

}  // namespace

std::vector<AcpAgentSpec> acp_agents() {
  std::vector<AcpAgentSpec> out = {
      {"claude", "Claude Code",
       {{"claude-agent-acp"}, {"npx", "-y", "@agentclientprotocol/claude-agent-acp"}},
       {},
       "needs Node.js and a Claude login: npm i -g @agentclientprotocol/claude-agent-acp"},
      {"codex", "Codex",
       {{"codex-acp"}, {"npx", "-y", "@agentclientprotocol/codex-acp"}},
       {},
       "needs Node.js and a ChatGPT login: npm i -g @agentclientprotocol/codex-acp"},
      {"gemini", "Gemini CLI",
       {{"gemini", "--acp"}, {"npx", "-y", "@google/gemini-cli", "--acp"}},
       {},
       "needs Node.js: npm i -g @google/gemini-cli"},
      {"fx", "fx", {{"~/.local/bin/fx", "acp"}, {"fx", "acp"}}, {}, "install fx from fx.sh"},
      {"opencode", "OpenCode", {{"~/.opencode/bin/opencode", "acp"}, {"opencode", "acp"}}, {}, "install it from opencode.ai"},
      {"grok", "Grok", {{"~/.grok/bin/grok", "agent", "stdio"}, {"grok", "agent", "stdio"}}, {},
       "install the Grok CLI from x.ai, then run grok login"},
  };
  // Point the adapters at the user's own CLIs when they are installed.
  if (std::string c = which("claude"); !c.empty()) out[0].env.emplace_back("CLAUDE_CODE_EXECUTABLE", c);
  if (std::string c = which("codex"); !c.empty()) out[1].env.emplace_back("CODEX_PATH", c);
  const char* home = std::getenv("HOME");
  if (home) {
    add_user_agents(out, std::string(home) + "/.gx/agents.json");
    add_user_agents(out, std::string(home) + "/.pikachu/agents.json");
  }
  return out;
}

const AcpAgentSpec* find_acp_agent(const std::vector<AcpAgentSpec>& agents, const std::string& id) {
  for (const auto& a : agents)
    if (a.id == id) return &a;
  return nullptr;
}

const std::vector<std::string>* acp_launch(const AcpAgentSpec& agent) {
  for (const auto& l : agent.launches)
    if (!which(l[0]).empty()) return &l;
  return nullptr;
}

bool acp_agent_installed(const AcpAgentSpec& agent) {
  const auto* launch = acp_launch(agent);
  return launch && ((*launch)[0] != "npx" || !which(agent.id).empty());
}

Value acp_initialize_params(bool interactive) {
  return Value(Object{
      {"protocolVersion", 1},
      {"clientCapabilities", Value(Object{{"fs", Value(Object{{"readTextFile", interactive}, {"writeTextFile", interactive}})},
                                          {"terminal", false},
                                          {"auth", Value(Object{{"terminal", interactive}})}})},
      {"clientInfo", Value(Object{{"name", "pikachu"}, {"title", "pikachu"}, {"version", PIKACHU_VERSION}})}});
}

}  // namespace ax
