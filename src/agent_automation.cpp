// First-party MCP helpers live outside the generic MCP catalog. Their names, lifetime and
// approval rules belong to this agent, independent of any project-provided server.
#include "agent.hpp"
#include "agent_internal.hpp"
#include "browser_helper.hpp"
#include "mcp.hpp"
#include "provider.hpp"

#include <cmath>
#include <cstdlib>
#include <set>

namespace ax {
using json::Array;
using json::Object;
using json::Value;

namespace {
McpServerConfig helper_config(const std::string& name, const std::string& playwright) {
  McpServerConfig server;
  server.id = server.name = name;
  const auto root = helper_root();
  if (root.empty()) return server;
  server.cwd = root.string();
  if (name == "browser") {
    server.command = "node";
    server.args = {(root / "browser.mjs").string()};
    server.env = {{"NODE_OPTIONS", ""}, {"NODE_PATH", ""}, {"PIKACHU_PLAYWRIGHT", playwright}};
  } else {
    server.command = (root / "pikachu-computer").string();
  }
  return server;
}
}

void Agent::stop_automation() {
  automation_.clear();
  tools_ready_ = false;
}

bool Agent::prepare_automation(Array& defs) {
  if (cfg_.policy) return true;
  for (const std::string name : {"browser", "computer"}) {
    if (!(name == "browser" ? cfg_.browser : cfg_.computer_use)) continue;
    const Value* saved = nullptr;
    for (const auto& d : defs) if (d["name"].as_str() == name) saved = &d;
    if (resumed_ && !saved) {
      fe_->notice(Frontend::Level::Warn, name + " was absent from the saved tools. Start a new conversation to enable it.");
      continue;
    }
    std::string error, playwright;
    if (name == "browser") {
      playwright = find_playwright(helper_root(), [&] {
        fe_->notice(Frontend::Level::Info, "downloading Playwright for browser control (about 3 MB, this once)");
      }, cancel_, error);
      if (playwright.empty()) {
        fe_->notice(Frontend::Level::Error, "Cannot get Playwright for browser control: " + visible(error) +
            ". For a pikachu built from source, run npm ci --prefix automation --ignore-scripts and configure again.");
        automation_.clear();
        return false;
      }
    }
    auto client = std::make_unique<McpClient>(helper_config(name, playwright));
    if (!client->connect(cfg_.cwd, error, cancel_) || client->tools().size() != 1 || client->tools()[0].name != name) {
      fe_->notice(Frontend::Level::Error, "Cannot start " + name + " helper: " + visible(error) +
          (name == "browser" ? ". Check that Node.js 20 or newer is installed." : ". Requires macOS 14+ and the installed helper."));
      automation_.clear();
      return false;
    }
    const auto& tool = client->tools().front();
    if (saved && !agent_detail::same((*saved)["input_schema"], tool.input_schema)) {
      fe_->notice(Frontend::Level::Warn, name + " schema changed. Start a new conversation to enable it.");
      continue;
    }
    if (!saved) defs.emplace_back(Object{{"name",name},{"description",tool.description},{"input_schema",tool.input_schema}});
    automation_[name] = std::move(client);
  }
  return true;
}

std::string Agent::check_automation(const std::string& name, const Value& input) const {
  if (!automation_.contains(name)) return "Not run: start a fresh session with " +
      std::string(name == "browser" ? "--browser" : "--computer-use") + " to enable this tool.";
  const auto& schema = automation_.at(name)->tools().front().input_schema;
  if (!input.is_object() || input["action"].as_str().empty()) return "Specify an action.";
  std::set<std::string> keys;
  for (const auto& [key, val] : input.members()) {
    const Value* prop = schema["properties"].find(key);
    if (!prop || !keys.insert(key).second) return "Unknown or duplicate parameter: " + key;
    const auto& type = (*prop)["type"].as_str();
    if ((type == "integer" && (!val.is_number() || std::trunc(val.as_num()) != val.as_num() || std::abs(val.as_num()) > 1e9)) || (type == "string" && !val.is_string()))
      return "Invalid type for " + key;
    if (prop->find("enum")) {
      bool found = false;
      for (const auto& option : (*prop)["enum"].items()) found |= option.as_str() == val.as_str();
      if (!found) return "Unsupported " + key;
    }
  }
  if (input["action"].as_str() == "screenshot" && cfg_.api == Api::OpenAICompletions) {
    const auto* model = find_provider_model(cfg_.provider, cfg_.model);
    if (!model || !model->images) return "This model accepts text only. Use snapshot instead.";
  }
  return "";
}

ToolTraits automation_traits(const std::string& name, const Value& input, ApprovalMode mode) {
  const auto& action = input["action"].as_str();
  const bool observes = action == "snapshot" || action == "tabs" || action == "apps" ||
                        action == "debug" || action == "wait" || action == "screenshot" || action == "status";
  // A browser runs in a separate profile with downloads disabled. Desktop input can edit workspace files.
  return {name == "computer" && !observes, false, mode != ApprovalMode::Yolo};
}
}
