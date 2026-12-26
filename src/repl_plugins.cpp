// Plugin commands answered by a server, and plugins asking about the model's processes (docs/plugins.md).
#include "mcp.hpp"
#include "plugins.hpp"
#include "repl.hpp"

namespace ax {

namespace {
constexpr int kCommandMs = 30000;
}

void Repl::set_agent(std::unique_ptr<Agent> next) {
  {
    std::lock_guard<std::mutex> g(agent_mu_);
    agent_.swap(next);
  }
  // The old agent, now in `next`, ends here without the lock, since that can take a while.
}

// Plugins ask on their connections' threads, at any time.
void Repl::answer_plugins() {
  mcp_.serve_plugins([this](const std::string& method, json::Value& result) {
    if (method != "serane/processes") return false;
    json::Array list;
    {
      std::lock_guard<std::mutex> g(agent_mu_);
      for (const Processes::View& p : agent_->processes().views())
        list.push_back(json::Object{{"id", p.id}, {"command", p.command}, {"running", p.running}, {"status", p.status}, {"log", p.log}});
    }
    result = json::Object{{"processes", std::move(list)}};
    return true;
  });
}

bool Repl::plugin_command(const std::string& input) {
  const auto& plugins = agent_->config().plugins;
  if (!plugins) return false;
  if (std::string prompt = plugins->expand(input); !prompt.empty()) {
    message_ = std::move(prompt);
    return true;
  }
  std::string arguments;
  const PluginCommand* c = plugins->answered(input, arguments);
  if (!c) return false;
  const RpcPeer::Reply r = mcp_.ask(c->server, c->source, "serane/command",
                                    json::Object{{"command", c->own_name}, {"arguments", arguments}, {"cwd", agent_->config().cwd}},
                                    kCommandMs, &g_cancel);
  if (g_cancel.exchange(false)) return true;
  if (!r.ok) {
    warn(c->name + " failed: " + (r.message.empty() ? "the plugin sent no answer" : r.message));
    return true;
  }
  if (const std::string& error = r.result["error"].as_str(); !error.empty()) warn(error);
  if (const std::string text = trim(r.result["text"].as_str()); !text.empty()) term_.out(visible(text) + "\n");
  message_ = r.result["prompt"].as_str();
  return true;
}

}  // namespace ax
