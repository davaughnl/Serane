// Plugin commands answered by a server, and plugins asking about the model's processes (docs/plugins.md).
#include "mcp.hpp"
#include "plugins.hpp"
#include "repl.hpp"
#include "util.hpp"

namespace ax {

namespace {

constexpr int kCommandMs = 30000;

// What a plugin is told about the model's processes.
json::Array describe_processes(const std::vector<Processes::View>& views) {
  json::Array list;
  for (const Processes::View& p : views)
    list.push_back(json::Object{
        {"id", p.id}, {"command", p.command}, {"running", p.running}, {"status", p.status}, {"log", p.log}});
  return list;
}

}  // namespace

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
    std::lock_guard<std::mutex> g(agent_mu_);
    result = json::Object{{"processes", describe_processes(agent_->processes().views())}};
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
  const PluginCommand* command = plugins->answered(input, arguments);
  if (command) ask_plugin(*command, arguments);
  return command != nullptr;
}

// Has the plugin's server answer one of its commands.
void Repl::ask_plugin(const PluginCommand& command, const std::string& arguments) {
  const json::Object request{{"command", command.own_name}, {"arguments", arguments}, {"cwd", agent_->config().cwd}};
  const RpcPeer::Reply reply = mcp_.ask(command.server, command.source, "serane/command", request, kCommandMs, &g_cancel);
  if (g_cancel.exchange(false)) return;
  if (!reply.ok) return warn(command.name + " failed: " + (reply.message.empty() ? "the plugin sent no answer" : reply.message));
  // It may complain, show something, and give the model a prompt, each on its own.
  if (const std::string& error = reply.result["error"].as_str(); !error.empty()) warn(error);
  if (const std::string text = trimmed(reply.result["text"].as_str()); !text.empty()) term_.out(visible(text) + "\n");
  message_ = reply.result["prompt"].as_str();
}

}  // namespace ax
