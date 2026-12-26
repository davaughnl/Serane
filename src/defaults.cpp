// The file holds the chosen provider under "provider" and each provider's own entry, an object, beside it.
#include "defaults.hpp"

#include <filesystem>
#include <set>

#include "agent.hpp"
#include "file_io.hpp"
#include "json.hpp"
#include "workspace.hpp"

namespace ax {
namespace {

std::string defaults_file() { return expand_home("~/.serane/defaults.json"); }

bool load(json::Value& root, std::string& error) {
  const std::string file = defaults_file();
  std::error_code ec;
  if (!std::filesystem::exists(file, ec)) {
    if (ec) error = ec.message();
    else root = json::Object{};
    return !ec;
  }
  std::string data;
  if (!read_all(file, data, error)) return false;
  if (json::try_parse(data, root, &error) && root.is_object()) return true;
  error = "invalid defaults file: " + file;
  return false;
}

bool save(const json::Value& root, std::string& error) { return write_all(defaults_file(), root.dump() + "\n", error); }

}  // namespace

void apply_defaults(Config& cfg, bool model_set, bool effort_set) {
  static const std::set<std::string> efforts{"default", "low", "medium", "high", "xhigh", "max"};
  json::Value root;
  std::string error;
  if (!load(root, error)) return;
  const auto& saved = root[cfg.provider];
  const std::string &model = saved["model"].as_str(), &effort = saved["effort"].as_str();
  if (!model_set && !model.empty()) cfg.model = model;
  if (!effort_set && efforts.count(effort)) cfg.effort = effort;
}

std::string default_provider() {
  json::Value root;
  std::string error;
  return load(root, error) ? root["provider"].as_str() : "";
}

bool save_default_provider(const std::string& provider, std::string& error) {
  json::Value root;
  if (!load(root, error)) return false;
  if (root["provider"].as_str() == provider) return true;
  root.set("provider", provider);
  return save(root, error);
}

bool save_default(const std::string& provider, const std::string& key, const std::string& value, std::string& error) {
  json::Value root;
  if (!load(root, error)) return false;
  json::Value entry = root[provider];
  if (!entry.is_object()) entry = json::Object{};
  entry.set(key, value);
  root.set(provider, std::move(entry));
  return save(root, error);
}

}  // namespace ax
