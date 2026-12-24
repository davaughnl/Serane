#include "provider.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>

#include "relay.hpp"
#include "tools.hpp"

namespace ax {
namespace {

using json::Object;
using json::Value;

bool fields(const Value& v, std::initializer_list<std::string_view> allowed, const std::string& where, std::string& error) {
  if (!v.is_object()) { error = where + " must be an object"; return false; }
  std::set<std::string> seen;
  for (const auto& [key, value] : v.members()) {
    if (!seen.insert(key).second) { error = where + ": duplicate field " + key; return false; }
    if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) {
      error = where + ": unknown field " + key;
      return false;
    }
  }
  return true;
}

bool text(const Value& v, const char* key, std::string& out, const std::string& where, std::string& error) {
  const Value* field = v.find(key);
  if (!field) return true;
  if (!field->is_string() || field->as_str().find('\0') != std::string::npos ||
      field->as_str().find_first_of("\r\n") != std::string::npos) {
    error = where + "." + key + " must be a single-line string";
    return false;
  }
  out = field->as_str();
  return true;
}

bool flag(const Value& v, const char* key, bool& out, const std::string& where, std::string& error) {
  const Value* field = v.find(key);
  if (!field) return true;
  if (!field->is_bool()) { error = where + "." + key + " must be a boolean"; return false; }
  out = field->as_bool();
  return true;
}

template<class T>
bool tokens(const Value& v, const char* key, T& out, const std::string& where, std::string& error) {
  const Value* field = v.find(key);
  if (!field) return true;
  const double n = field->as_num();
  if (!field->is_number() || !std::isfinite(n) || n < 1 || n > 1000000000 || std::floor(n) != n) {
    error = where + "." + key + " must be a positive integer of at most 1000000000 tokens";
    return false;
  }
  out = static_cast<T>(n);
  return true;
}

bool env_name(const std::string& name) {
  if (name.empty() || !(std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_')) return false;
  return std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '_'; });
}

bool url(const std::string& value) {
  const size_t prefix = value.rfind("https://", 0) == 0 ? 8 : value.rfind("http://", 0) == 0 ? 7 : 0;
  return prefix && value.size() > prefix && value.find_first_of(" \t\r\n") == std::string::npos;
}

bool read_models(Provider& p, const Value& value, const std::string& where, std::string& error) {
  if (!value.is_array() || value.items().empty()) { error = where + " must be a nonempty array"; return false; }
  std::set<std::string> ids;
  for (const Value& entry : value.items()) {
    if (!fields(entry, {"id", "contextWindow", "maxTokens", "reasoning", "images"}, where, error)) return false;
    std::string id;
    if (!text(entry, "id", id, where, error)) return false;
    if (id.empty() || !ids.insert(id).second) { error = where + " needs nonempty, unique model ids"; return false; }
    auto found = std::find_if(p.models.begin(), p.models.end(), [&](const ProviderModel& m) { return m.id == id; });
    ProviderModel m = found == p.models.end() ? ProviderModel{id} : *found;
    if (!tokens(entry, "contextWindow", m.context_window, where, error) ||
        !tokens(entry, "maxTokens", m.max_tokens, where, error) || !flag(entry, "reasoning", m.reasoning, where, error) ||
        !flag(entry, "images", m.images, where, error)) return false;
    if (m.context_window && m.max_tokens > m.context_window) {
      error = where + ": maxTokens exceeds contextWindow for " + id;
      return false;
    }
    if (found == p.models.end()) p.models.push_back(std::move(m));
    else *found = std::move(m);
  }
  return true;
}

bool read_messages_compat(Provider& p, const Value& value, const std::string& where, std::string& error) {
  if (!fields(value, {"cacheControl", "thinking", "effort", "fallbacks"}, where, error)) return false;
  auto& m = p.messages;
  return flag(value, "cacheControl", m.cache_control, where, error) && flag(value, "thinking", m.thinking, where, error) &&
         flag(value, "effort", m.effort, where, error) && flag(value, "fallbacks", m.fallbacks, where, error);
}

bool read_compat(Provider& p, const Value& value, const std::string& where, std::string& error) {
  if (p.api == Api::AnthropicMessages) return read_messages_compat(p, value, where, error);
  if (p.api != Api::OpenAICompletions) {
    error = where + " is only supported for openai-completions and anthropic-messages";
    return false;
  }
  if (!fields(value, {"maxTokensField", "systemRole", "streamUsage", "reasoningEffort", "reasoningReplay"}, where, error)) return false;
  auto& c = p.completions;
  if (!text(value, "maxTokensField", c.max_tokens_field, where, error) ||
      !text(value, "systemRole", c.system_role, where, error) || !flag(value, "streamUsage", c.stream_usage, where, error) ||
      !flag(value, "reasoningEffort", c.reasoning_effort, where, error) ||
      !flag(value, "reasoningReplay", c.reasoning_replay, where, error)) return false;
  if ((c.max_tokens_field != "max_tokens" && c.max_tokens_field != "max_completion_tokens") ||
      (c.system_role != "system" && c.system_role != "developer")) {
    error = where + ": maxTokensField must be max_tokens or max_completion_tokens; systemRole must be system or developer";
    return false;
  }
  return true;
}

bool read_headers(Provider& p, const Value& value, const std::string& where, std::string& error) {
  if (!value.is_object()) { error = where + " must be an object"; return false; }
  std::set<std::string> seen;
  for (const auto& [name, header] : value.members()) {
    std::string lower = name;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (name.empty() || !std::all_of(name.begin(), name.end(), [](unsigned char c) {
          return std::isalnum(c) || std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
        }) || !seen.insert(lower).second || lower == "authorization" || lower == "x-api-key" ||
        lower == "host" || lower == "content-length" || lower == "content-type" || lower == "accept") {
      error = where + ": invalid, duplicate, or reserved header " + name;
      return false;
    }
    std::string val;
    if (!text(value, name.c_str(), val, where, error)) return false;
    if (!val.empty() && val[0] == '$' && !env_name(val.substr(1))) {
      error = where + ": environment references must have the form $VARIABLE";
      return false;
    }
    // Header overrides are case-insensitive, just like HTTP.
    for (auto it = p.headers.begin(); it != p.headers.end();) {
      std::string old = it->first;
      for (char& c : old) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (old == lower) it = p.headers.erase(it); else ++it;
    }
    p.headers[name] = std::move(val);
  }
  return true;
}

bool read_provider(Provider& p, const Value& entry, bool fresh, const std::string& where, std::string& error) {
  if (!fields(entry, {"name", "api", "baseUrl", "modelsUrl", "apiKeyEnv", "baseUrlEnv", "requiresKey",
                      "models", "defaultModel", "compat", "headers", "websocket"}, where, error)) return false;
  std::string api(api_name(p.api));
  if (entry.find("baseUrl") && !entry.find("modelsUrl")) p.models_url.clear();
  if (!text(entry, "name", p.label, where, error) || !text(entry, "api", api, where, error) ||
      !text(entry, "baseUrl", p.base_url, where, error) || !text(entry, "modelsUrl", p.models_url, where, error) ||
      !text(entry, "apiKeyEnv", p.key_env, where, error) || !text(entry, "baseUrlEnv", p.base_env, where, error) ||
      !flag(entry, "requiresKey", p.requires_key, where, error) || !flag(entry, "websocket", p.websocket, where, error))
    return false;
  if ((fresh && !entry.find("api")) || !parse_api(api, p.api)) {
    error = where + ".api must be anthropic-messages, openai-responses, or openai-completions";
    return false;
  }
  if (p.websocket && p.api != Api::OpenAIResponses) {
    error = where + ".websocket is only supported for openai-responses";
    return false;
  }
  if (!url(p.base_url) || (!p.models_url.empty() && !url(p.models_url))) {
    error = where + ": baseUrl and modelsUrl must be absolute HTTP(S) URLs";
    return false;
  }
  while (p.base_url.back() == '/') p.base_url.pop_back();
  if ((!p.key_env.empty() && !env_name(p.key_env)) || (!p.base_env.empty() && !env_name(p.base_env)) ||
      (p.requires_key && p.key_env.empty())) {
    error = where + ": apiKeyEnv and baseUrlEnv must name environment variables; apiKeyEnv is required unless requiresKey is false";
    return false;
  }
  if (const Value* models = entry.find("models"); models && !read_models(p, *models, where + ".models", error)) return false;
  if (p.models.empty()) { error = where + ".models must specify at least one model"; return false; }
  if (const Value* compat = entry.find("compat"); compat && !read_compat(p, *compat, where + ".compat", error)) return false;
  if (const Value* headers = entry.find("headers"); headers && !read_headers(p, *headers, where + ".headers", error)) return false;
  if (entry.find("defaultModel")) {
    std::string id;
    if (!text(entry, "defaultModel", id, where, error)) return false;
    const auto model = std::find_if(p.models.begin(), p.models.end(), [&](const auto& m) { return m.id == id; });
    if (model == p.models.end()) { error = where + ".defaultModel must name a configured model"; return false; }
    std::rotate(p.models.begin(), model, model + 1);
  }
  return true;
}

}  // namespace

bool merge_provider_config(std::vector<Provider>& list, const Value& config, std::string& error) {
  error.clear();
  if (!fields(config, {"providers", "$schema"}, "models.json", error)) return false;
  const Value& entries = config["providers"];
  if (!entries.is_object()) { error = "models.json.providers must be an object"; return false; }
  auto merged = list;
  std::set<std::string> seen;
  for (const auto& [id, entry] : entries.members()) {
    if (id.empty() || id.size() > 64 || !std::all_of(id.begin(), id.end(), [](unsigned char c) {
          return std::isalnum(c) || c == '-' || c == '_';
        }) || !seen.insert(id).second || id == "codex" || id == "grok" || id == "chatgpt") {
      error = "models.json: invalid, duplicate, or reserved provider id " + id;
      return false;
    }
    auto found = std::find_if(merged.begin(), merged.end(), [&](const auto& p) { return p.id == id; });
    const bool fresh = found == merged.end();
    Provider p = fresh ? Provider{} : *found;
    if (fresh) p.id = p.label = id;
    if (!read_provider(p, entry, fresh, "providers." + id, error)) return false;
    if (fresh) merged.push_back(std::move(p)); else *found = std::move(p);
  }
  list = std::move(merged);  // malformed configuration never leaves a partially updated registry
  return true;
}

Value describe_provider(const Provider& p) {
  json::Array models;
  for (const ProviderModel& m : p.models) {
    Object entry{{"id", m.id}, {"reasoning", m.reasoning}, {"images", m.images}};
    if (m.context_window) entry.emplace_back("contextWindow", static_cast<double>(m.context_window));
    if (m.max_tokens) entry.emplace_back("maxTokens", m.max_tokens);
    models.emplace_back(std::move(entry));
  }
  Object entry{{"name", p.label}, {"api", std::string(api_name(p.api))}, {"baseUrl", std::string(kRelayOrigin)},
               {"requiresKey", false}, {"models", Value(std::move(models))}};
  if (p.api == Api::OpenAICompletions) {
    const CompletionsOptions& c = p.completions;
    entry.emplace_back("compat", Value(Object{{"maxTokensField", c.max_tokens_field}, {"systemRole", c.system_role},
                                              {"streamUsage", c.stream_usage}, {"reasoningEffort", c.reasoning_effort},
                                              {"reasoningReplay", c.reasoning_replay}}));
  } else if (p.api == Api::AnthropicMessages) {
    const MessagesOptions& m = p.messages;
    entry.emplace_back("compat", Value(Object{{"cacheControl", m.cache_control}, {"thinking", m.thinking},
                                              {"effort", m.effort}, {"fallbacks", m.fallbacks}}));
  }
  return Value(Object{{"providers", Value(Object{{p.id, Value(std::move(entry))}})}});
}

bool load_provider_config(std::vector<Provider>& list, std::string& error) {
  const char* override = std::getenv("PIKACHU_MODELS_FILE");
  const bool explicit_path = override && *override;
  const std::string path = explicit_path ? expand_home(override) : expand_home("~/.pikachu/models.json");
  std::error_code ec;
  const bool exists = std::filesystem::exists(path, ec);
  if (!exists && !ec && !explicit_path) return true;
  if (ec || !exists) { error = "cannot read provider configuration " + path; return false; }
  const auto size = std::filesystem::file_size(path, ec);
  if (ec || size > 1024 * 1024) { error = "provider configuration must be a file of at most 1 MiB: " + path; return false; }
  std::ifstream file(path);
  const std::string contents((std::istreambuf_iterator<char>(file)), {});
  if (!file || file.bad()) { error = "cannot read provider configuration " + path; return false; }
  Value root;
  std::string parse_error;
  if (!json::try_parse(contents, root, &parse_error)) { error = path + ": invalid JSON: " + parse_error; return false; }
  if (!merge_provider_config(list, root, error)) { error = path + ": " + error; return false; }
  return true;
}

}  // namespace ax
