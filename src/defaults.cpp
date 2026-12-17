#include "defaults.hpp"

#include <filesystem>
#include "agent.hpp"
#include "file_io.hpp"
#include "json.hpp"
#include "workspace.hpp"

namespace ax {
namespace {
std::string path() { return expand_home("~/.pikachu/defaults.json"); }

bool read_defaults(json::Value& root, std::string& error) {
  const std::string file = path();
  std::error_code ec;
  if (!std::filesystem::exists(file, ec)) {
    if (ec) { error = ec.message(); return false; }
    root = json::Object{};
    return true;
  }
  std::string data;
  if (!read_all(file, data, error)) return false;
  if (!json::try_parse(data, root, &error) || !root.is_object()) {
    error = "invalid defaults file: " + file;
    return false;
  }
  return true;
}
}

void apply_defaults(Config& cfg, bool model_set, bool effort_set) {
  json::Value root;
  std::string error;
  if (!read_defaults(root, error)) return;
  const auto& saved = root[cfg.provider];
  const std::string& model = saved["model"].as_str();
  const std::string& effort = saved["effort"].as_str();
  if (!model_set && !model.empty()) cfg.model = model;
  if (!effort_set && (effort == "default" || effort == "low" || effort == "medium" || effort == "high" ||
                      effort == "xhigh" || effort == "max")) cfg.effort = effort;
}

bool save_default(const std::string& provider, const std::string& key, const std::string& value, std::string& error) {
  json::Value root;
  if (!read_defaults(root, error)) return false;
  json::Value entry = root[provider];
  if (!entry.is_object()) entry = json::Object{};
  entry.set(key, value);
  root.set(provider, std::move(entry));
  return write_all(path(), root.dump() + "\n", error);
}
}
