// The first-party browser and computer helpers. They are MCP servers, but their names, lifetime and approval
// rules belong to the agent, apart from any server a project provides.
#include <cmath>
#include <cstdlib>
#include <set>

#include "agent.hpp"
#include "agent_internal.hpp"
#include "browser_helper.hpp"
#include "mcp.hpp"
#include "provider.hpp"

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
    server.env = {{"NODE_OPTIONS", ""}, {"NODE_PATH", ""}, {"SERANE_PLAYWRIGHT", playwright}};
  } else {
    server.command = (root / "serane-computer").string();
  }
  return server;
}

bool is_integer(const Value& v) {
  return v.is_number() && std::trunc(v.as_num()) == v.as_num() && std::abs(v.as_num()) <= 1e9;
}

const Value* definition_of(const Array& defs, const std::string& name) {
  const Value* found = nullptr;
  for (const Value& d : defs)
    if (d["name"].as_str() == name) found = &d;
  return found;
}

// Why the value of a parameter doesn't fit its schema, or "".
std::string check_parameter(const std::string& key, const Value& value, const Value& property) {
  const std::string& type = property["type"].as_str();
  if ((type == "integer" && !is_integer(value)) || (type == "string" && !value.is_string()))
    return "Invalid type for " + key;
  if (!property.find("enum")) return "";
  for (const Value& option : property["enum"].items())
    if (option.as_str() == value.as_str()) return "";
  return "Unsupported " + key;
}

std::string check_parameters(const Value& input, const Value& schema) {
  std::set<std::string> keys;
  for (const auto& [key, value] : input.members()) {
    const Value* property = schema["properties"].find(key);
    if (!property || !keys.insert(key).second) return "Unknown or duplicate parameter: " + key;
    if (std::string why = check_parameter(key, value, *property); !why.empty()) return why;
  }
  return "";
}

}  // namespace

void Agent::stop_automation() {
  automation_.clear();
  tools_ready_ = false;
}

bool Agent::prepare_automation(Array& defs) {
  if (cfg_.policy) return true;
  for (const std::string name : {"browser", "computer"}) {
    const bool browser = name == "browser";
    if (!(browser ? cfg_.browser : cfg_.computer_use)) continue;
    const Value* saved = definition_of(defs, name);
    if (resumed_ && !saved) {
      fe_->notice(Frontend::Level::Warn, name + " was absent from the saved tools. Start a new conversation to enable it.");
      continue;
    }
    const auto fail = [&](const std::string& message) {
      fe_->notice(Frontend::Level::Error, message);
      automation_.clear();
      return false;
    };
    std::string error, playwright;
    if (browser) {
      const auto downloading = [&] {
        fe_->notice(Frontend::Level::Info, "downloading Playwright for browser control (about 3 MB, this once)");
      };
      playwright = find_playwright(helper_root(), downloading, cancel_, error);
      if (playwright.empty())
        return fail("Cannot get Playwright for browser control: " + visible(error) +
                    ". For a serane built from source, run npm ci --prefix automation --ignore-scripts and configure again.");
    }
    auto client = std::make_unique<McpClient>(helper_config(name, playwright));
    if (!client->connect(cfg_.cwd, error, cancel_) || client->tools().size() != 1 || client->tools()[0].name != name)
      return fail("Cannot start " + name + " helper: " + visible(error) +
                  (browser ? ". Check that Node.js 20 or newer is installed." : ". Requires macOS 14+ and the installed helper."));
    const McpTool& tool = client->tools().front();
    if (saved && !agent_detail::same((*saved)["input_schema"], tool.input_schema)) {
      fe_->notice(Frontend::Level::Warn, name + " schema changed. Start a new conversation to enable it.");
      continue;
    }
    if (!saved)
      defs.emplace_back(Object{{"name", name}, {"description", tool.description}, {"input_schema", tool.input_schema}});
    automation_[name] = std::move(client);
  }
  return true;
}

std::string Agent::check_automation(const std::string& name, const Value& input) const {
  if (!automation_.contains(name))
    return std::string("Not run: start a fresh session with ") + (name == "browser" ? "--browser" : "--computer-use") +
           " to enable this tool.";
  if (!input.is_object() || input["action"].as_str().empty()) return "Specify an action.";
  const Value& schema = automation_.at(name)->tools().front().input_schema;
  if (std::string why = check_parameters(input, schema); !why.empty()) return why;
  if (input["action"].as_str() == "screenshot" && cfg_.api == Api::OpenAICompletions) {
    const auto* model = find_provider_model(cfg_.provider, cfg_.model);
    if (!model || !model->images) return "This model accepts text only. Use snapshot instead.";
  }
  return "";
}

ToolTraits automation_traits(const std::string& name, const Value& input, ApprovalMode mode) {
  const std::string& action = input["action"].as_str();
  const bool observes = action == "snapshot" || action == "tabs" || action == "apps" || action == "debug" ||
                        action == "wait" || action == "screenshot" || action == "status";
  // A browser runs in a separate profile with downloads disabled. Desktop input can edit workspace files.
  return {name == "computer" && !observes, false, mode != ApprovalMode::Sudo};
}

}  // namespace ax
