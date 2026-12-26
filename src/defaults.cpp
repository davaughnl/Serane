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

bool parse(const std::string& file, json::Value& root, std::string& error) {
  std::string data;
  if (!read_all(file, data, error)) return false;
  if (json::try_parse(data, root, &error) && root.is_object()) return true;
  error = "invalid defaults file: " + file;
  return false;
}

// The saved choices; an empty object if none were saved yet.
bool load(json::Value& root, std::string& error) {
  const std::string file = defaults_file();
  std::error_code ec;
  const bool exists = std::filesystem::exists(file, ec);
  if (ec) error = ec.message();
  else if (exists) return parse(file, root, error);
  else root = json::Object{};
  return !ec;
}

bool known_effort(const std::string& effort) {
  static const std::set<std::string> efforts{"default", "low", "medium", "high", "xhigh", "max"};
  return efforts.count(effort) > 0;
}

// Loads, lets `change` edit, and writes the file back if it says there was a change.
template <class Change>
bool update_file(std::string& error, Change change) {
  json::Value root;
  if (!load(root, error)) return false;
  return !change(root) || write_all(defaults_file(), root.dump() + "\n", error);
}

}  // namespace

void apply_defaults(Config& cfg, bool model_set, bool effort_set) {
  json::Value root;
  std::string error;
  if (!load(root, error)) return;
  const json::Value& saved = root[cfg.provider];
  if (const std::string& model = saved["model"].as_str(); !model_set && !model.empty()) cfg.model = model;
  if (const std::string& effort = saved["effort"].as_str(); !effort_set && known_effort(effort)) cfg.effort = effort;
}

std::string default_provider() {
  json::Value root;
  std::string error;
  return load(root, error) ? root["provider"].as_str() : "";
}

bool save_default_provider(const std::string& provider, std::string& error) {
  return update_file(error, [&](json::Value& root) {
    if (root["provider"].as_str() == provider) return false;
    root.set("provider", provider);
    return true;
  });
}

bool save_default(const std::string& provider, const std::string& key, const std::string& value, std::string& error) {
  return update_file(error, [&](json::Value& root) {
    json::Value entry = root[provider];
    if (!entry.is_object()) entry = json::Object{};
    entry.set(key, value);
    root.set(provider, std::move(entry));
    return true;
  });
}

}  // namespace ax
