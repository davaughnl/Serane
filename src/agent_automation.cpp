// The first-party browser and computer helpers. They are MCP servers, but their names, lifetime and approval
// rules belong to the agent, apart from any server a project provides.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <set>
#include <string>
#include <utility>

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
  if (name != "browser") {
    server.command = (root / "serane-computer").string();
    return server;
  }
  server.command = "node";
  server.args = {(root / "browser.mjs").string()};
  server.env = {{"NODE_OPTIONS", ""}, {"NODE_PATH", ""}, {"SERANE_PLAYWRIGHT", playwright}};
  return server;
}

// Connects to a helper, which has to offer exactly the one tool of its name. Null with `error` if it can't.
std::unique_ptr<McpClient> start_helper(const std::string& name, const std::string& playwright, const std::string& cwd,
                                        const std::atomic<bool>* cancel, std::string& error) {
  auto client = std::make_unique<McpClient>(helper_config(name, playwright));
  if (!client->connect(cwd, error, cancel) || client->tools().size() != 1 || client->tools()[0].name != name)
    return nullptr;
  return client;
}

bool is_integer(const Value& v) {
  return v.is_number() && std::trunc(v.as_num()) == v.as_num() && std::abs(v.as_num()) <= 1e9;
}

// The last saved definition with this name, or null.
const Value* definition_of(const Array& defs, const std::string& name) {
  const auto found = std::find_if(defs.rbegin(), defs.rend(), [&](const Value& d) { return d["name"].as_str() == name; });
  return found == defs.rend() ? nullptr : &*found;
}

bool fits_type(const Value& value, const std::string& type) {
  if (type == "integer") return is_integer(value);
  return type != "string" || value.is_string();
}

bool allowed_value(const Value& value, const Value& property) {
  if (!property.find("enum")) return true;
  const auto& options = property["enum"].items();
  return std::ranges::any_of(options, [&](const Value& option) { return option.as_str() == value.as_str(); });
}

// Why the input doesn't fit the schema, or "".
std::string check_parameters(const Value& input, const Value& schema) {
  std::set<std::string> keys;
  for (const auto& [key, value] : input.members()) {
    const Value* property = schema["properties"].find(key);
    if (!property || !keys.insert(key).second) return "Unknown or duplicate parameter: " + key;
    if (!fits_type(value, (*property)["type"].as_str())) return "Invalid type for " + key;
    if (!allowed_value(value, *property)) return "Unsupported " + key;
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
  const std::pair<std::string, bool> helpers[] = {{"browser", cfg_.browser}, {"computer", cfg_.computer_use}};
  const auto warn = [&](const std::string& message) { fe_->notice(Frontend::Level::Warn, message); };
  const auto fail = [&](const std::string& message) {
    fe_->notice(Frontend::Level::Error, message);
    automation_.clear();
    return false;
  };
  for (const auto& [name, wanted] : helpers) {
    if (!wanted) continue;
    const Value* saved = definition_of(defs, name);
    if (resumed_ && !saved) {
      warn(name + " was absent from the saved tools. Start a new conversation to enable it.");
      continue;
    }
    const bool browser = name == "browser";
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
    std::unique_ptr<McpClient> client = start_helper(name, playwright, cfg_.cwd, cancel_, error);
    if (!client)
      return fail("Cannot start " + name + " helper: " + visible(error) +
                  (browser ? ". Check that Node.js 20 or newer is installed." : ". Requires macOS 14+ and the installed helper."));
    const McpTool& tool = client->tools().front();
    if (!saved) {
      defs.emplace_back(Object{{"name", name}, {"description", tool.description}, {"input_schema", tool.input_schema}});
    } else if (!agent_detail::same((*saved)["input_schema"], tool.input_schema)) {
      warn(name + " schema changed. Start a new conversation to enable it.");
      continue;
    }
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
