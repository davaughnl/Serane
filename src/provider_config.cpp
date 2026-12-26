#include "provider.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <tuple>
#include <utility>

#include "relay.hpp"
#include "tools.hpp"
#include "util.hpp"

namespace ax {
namespace {

using json::Object;
using json::Value;

constexpr double kMaxTokens = 1000000000;
constexpr std::uintmax_t kMaxFileBytes = 1024 * 1024;

// The keys of each "compat" object and what they set, in the order they are read and written.
constexpr auto kCompletionsFields = std::make_tuple(
    std::pair{"maxTokensField", &CompletionsOptions::max_tokens_field},
    std::pair{"systemRole", &CompletionsOptions::system_role},
    std::pair{"streamUsage", &CompletionsOptions::stream_usage},
    std::pair{"reasoningEffort", &CompletionsOptions::reasoning_effort},
    std::pair{"reasoningReplay", &CompletionsOptions::reasoning_replay});
constexpr auto kMessagesFields = std::make_tuple(
    std::pair{"cacheControl", &MessagesOptions::cache_control}, std::pair{"thinking", &MessagesOptions::thinking},
    std::pair{"effort", &MessagesOptions::effort}, std::pair{"fallbacks", &MessagesOptions::fallbacks});

// ---- reading one object of the file ----

// An object of the file: where it is, for the errors, and where to put what is wrong with it.
class Section {
 public:
  Section(const Value& value, std::string where, std::string& error)
      : value_(value), where_(std::move(where)), error_(error) {}

  const Value& value() const { return value_; }
  const Value* find(const char* key) const { return value_.find(key); }

  // Says what is wrong; `what` follows the object's path.
  bool fail(const std::string& what) const {
    error_ = where_ + what;
    return false;
  }

  // A value inside this one that its errors don't name apart from it.
  Section same_path(const Value& value) const { return {value, where_, error_}; }
  Section child(const Value& value, const std::string& key) const { return {value, where_ + "." + key, error_}; }

  // An object with no fields but these, each at most once.
  bool only(std::initializer_list<std::string_view> allowed) const {
    if (!value_.is_object()) return fail(" must be an object");
    std::set<std::string> seen;
    for (const auto& [key, unused] : value_.members()) {
      if (!seen.insert(key).second) return fail(": duplicate field " + key);
      if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) return fail(": unknown field " + key);
    }
    return true;
  }

  // Each of these leaves `out` alone if the field is missing.
  bool read(const char* key, std::string& out) const {
    const Value* field = find(key);
    if (!field) return true;
    constexpr std::string_view kNotInALine("\0\r\n", 3);
    if (!field->is_string() || field->as_str().find_first_of(kNotInALine) != std::string::npos)
      return fail("." + std::string(key) + " must be a single-line string");
    out = field->as_str();
    return true;
  }

  bool read(const char* key, bool& out) const {
    const Value* field = find(key);
    if (!field) return true;
    if (!field->is_bool()) return fail("." + std::string(key) + " must be a boolean");
    out = field->as_bool();
    return true;
  }

  template <class T>
  bool tokens(const char* key, T& out) const {
    const Value* field = find(key);
    if (!field) return true;
    const double n = field->as_num();
    if (!field->is_number() || !std::isfinite(n) || n < 1 || n > kMaxTokens || std::floor(n) != n)
      return fail("." + std::string(key) + " must be a positive integer of at most 1000000000 tokens");
    out = static_cast<T>(n);
    return true;
  }

  // The fields of a table into the members of `target`, stopping at the first that is wrong.
  template <class Target, class Table>
  bool read_table(const Table& table, Target& target) const {
    return std::apply([&](const auto&... f) { return (read(f.first, target.*(f.second)) && ...); }, table);
  }

 private:
  const Value& value_;
  std::string where_;
  std::string& error_;
};

// ---- what values may be ----

bool alnum_or(unsigned char c, std::string_view others) {
  return std::isalnum(c) || others.find(static_cast<char>(c)) != std::string_view::npos;
}

bool all_alnum_or(const std::string& s, std::string_view others) {
  return std::all_of(s.begin(), s.end(), [others](unsigned char c) { return alnum_or(c, others); });
}

bool env_name(const std::string& name) {
  return !name.empty() && !std::isdigit(static_cast<unsigned char>(name[0])) && all_alnum_or(name, "_");
}

bool url(const std::string& value) {
  for (const std::string_view scheme : {"https://", "http://"})
    if (value.rfind(scheme, 0) == 0)
      return value.size() > scheme.size() && value.find_first_of(" \t\r\n") == std::string::npos;
  return false;
}

bool provider_id(const std::string& id) {
  if (id.empty() || id.size() > 64 || !all_alnum_or(id, "-_")) return false;
  return id != "codex" && id != "grok" && id != "chatgpt";  // signed-in providers
}

// Not one that serane sets itself; `lower` is the name in lower case.
bool header_name(const std::string& name, const std::string& lower) {
  static const std::set<std::string> kReserved = {"authorization", "x-api-key",    "host",
                                                  "content-length", "content-type", "accept"};
  return !name.empty() && all_alnum_or(name, "!#$%&'*+-.^_`|~") && !kReserved.count(lower);
}

// ---- the parts of a provider ----

auto find_model(std::vector<ProviderModel>& models, const std::string& id) {
  return std::find_if(models.begin(), models.end(), [&](const ProviderModel& m) { return m.id == id; });
}

// An entry of "models": a new one, or changes to the one with its id.
bool read_model(Provider& p, const Section& entry, std::set<std::string>& ids) {
  if (!entry.only({"id", "contextWindow", "maxTokens", "reasoning", "images"})) return false;
  std::string id;
  if (!entry.read("id", id)) return false;
  if (id.empty() || !ids.insert(id).second) return entry.fail(" needs nonempty, unique model ids");
  const auto found = find_model(p.models, id);
  const bool fresh = found == p.models.end();
  ProviderModel m = fresh ? ProviderModel{id} : *found;
  if (!entry.tokens("contextWindow", m.context_window) || !entry.tokens("maxTokens", m.max_tokens) ||
      !entry.read("reasoning", m.reasoning) || !entry.read("images", m.images))
    return false;
  if (m.context_window && m.max_tokens > m.context_window)
    return entry.fail(": maxTokens exceeds contextWindow for " + id);
  if (fresh) p.models.push_back(std::move(m));
  else *found = std::move(m);
  return true;
}

bool read_models(Provider& p, const Section& models) {
  if (!models.value().is_array() || models.value().items().empty()) return models.fail(" must be a nonempty array");
  std::set<std::string> ids;
  for (const Value& entry : models.value().items())
    if (!read_model(p, models.same_path(entry), ids)) return false;
  return true;
}

bool read_completions_compat(CompletionsOptions& c, const Section& compat) {
  if (!compat.only({"maxTokensField", "systemRole", "streamUsage", "reasoningEffort", "reasoningReplay"}) ||
      !compat.read_table(kCompletionsFields, c))
    return false;
  const bool field_ok = c.max_tokens_field == "max_tokens" || c.max_tokens_field == "max_completion_tokens";
  const bool role_ok = c.system_role == "system" || c.system_role == "developer";
  if (field_ok && role_ok) return true;
  return compat.fail(": maxTokensField must be max_tokens or max_completion_tokens; systemRole must be system or developer");
}

bool read_compat(Provider& p, const Section& compat) {
  switch (p.api) {
    case Api::AnthropicMessages:
      return compat.only({"cacheControl", "thinking", "effort", "fallbacks"}) &&
             compat.read_table(kMessagesFields, p.messages);
    case Api::OpenAICompletions: return read_completions_compat(p.completions, compat);
    default: return compat.fail(" is only supported for openai-completions and anthropic-messages");
  }
}

bool read_headers(Provider& p, const Section& headers) {
  if (!headers.value().is_object()) return headers.fail(" must be an object");
  std::set<std::string> seen;
  for (const auto& [name, unused] : headers.value().members()) {
    const std::string lower = lowered(name);
    if (!header_name(name, lower) || !seen.insert(lower).second)
      return headers.fail(": invalid, duplicate, or reserved header " + name);
    std::string value;
    if (!headers.read(name.c_str(), value)) return false;
    if (!value.empty() && value[0] == '$' && !env_name(value.substr(1)))
      return headers.fail(": environment references must have the form $VARIABLE");
    // Header overrides are case-insensitive, just like HTTP.
    std::erase_if(p.headers, [&](const auto& old) { return lowered(old.first) == lower; });
    p.headers[name] = std::move(value);
  }
  return true;
}

// The protocol and where to reach it.
bool read_connection(Provider& p, const Section& entry, bool fresh) {
  std::string api(api_name(p.api));
  if (entry.find("baseUrl") && !entry.find("modelsUrl")) p.models_url.clear();
  if (!entry.read("name", p.label) || !entry.read("api", api) || !entry.read("baseUrl", p.base_url) ||
      !entry.read("modelsUrl", p.models_url) || !entry.read("apiKeyEnv", p.key_env) ||
      !entry.read("baseUrlEnv", p.base_env) || !entry.read("requiresKey", p.requires_key) ||
      !entry.read("websocket", p.websocket))
    return false;
  if ((fresh && !entry.find("api")) || !parse_api(api, p.api))
    return entry.fail(".api must be anthropic-messages, openai-responses, or openai-completions");
  if (p.websocket && p.api != Api::OpenAIResponses) return entry.fail(".websocket is only supported for openai-responses");
  if (!url(p.base_url) || (!p.models_url.empty() && !url(p.models_url)))
    return entry.fail(": baseUrl and modelsUrl must be absolute HTTP(S) URLs");
  while (p.base_url.back() == '/') p.base_url.pop_back();
  const auto usable = [](const std::string& name) { return name.empty() || env_name(name); };
  if (!usable(p.key_env) || !usable(p.base_env) || (p.requires_key && p.key_env.empty()))
    return entry.fail(
        ": apiKeyEnv and baseUrlEnv must name environment variables; apiKeyEnv is required unless requiresKey is false");
  return true;
}

// The default model goes first.
bool read_default_model(Provider& p, const Section& entry) {
  if (!entry.find("defaultModel")) return true;
  std::string id;
  if (!entry.read("defaultModel", id)) return false;
  const auto model = find_model(p.models, id);
  if (model == p.models.end()) return entry.fail(".defaultModel must name a configured model");
  std::rotate(p.models.begin(), model, model + 1);
  return true;
}

bool read_provider(Provider& p, const Section& entry, bool fresh) {
  if (!entry.only({"name", "api", "baseUrl", "modelsUrl", "apiKeyEnv", "baseUrlEnv", "requiresKey", "models",
                   "defaultModel", "compat", "headers", "websocket"}) ||
      !read_connection(p, entry, fresh))
    return false;
  // A part that may be left out.
  const auto part = [&](const char* key, bool (*read)(Provider&, const Section&)) {
    const Value* value = entry.find(key);
    return !value || read(p, entry.child(*value, key));
  };
  if (!part("models", read_models)) return false;
  if (p.models.empty()) return entry.fail(".models must specify at least one model");
  return part("compat", read_compat) && part("headers", read_headers) && read_default_model(p, entry);
}

template <class Options, class Table>
Value compat_object(const Table& table, const Options& options) {
  Object out;
  std::apply([&](const auto&... f) { (out.emplace_back(f.first, options.*(f.second)), ...); }, table);
  return Value(std::move(out));
}

// The whole of a small file.
bool read_small_file(const std::string& path, std::string& contents, std::string& error) {
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec || size > kMaxFileBytes) {
    error = "provider configuration must be a file of at most 1 MiB: " + path;
    return false;
  }
  std::ifstream file(path);
  contents.assign(std::istreambuf_iterator<char>(file), {});
  if (!file || file.bad()) {
    error = "cannot read provider configuration " + path;
    return false;
  }
  return true;
}

}  // namespace

bool merge_provider_config(std::vector<Provider>& list, const Value& config, std::string& error) {
  error.clear();
  const Section root(config, "models.json", error);
  if (!root.only({"providers", "$schema"})) return false;
  const Value& entries = config["providers"];
  if (!entries.is_object()) return root.fail(".providers must be an object");
  auto merged = list;
  std::set<std::string> seen;
  for (const auto& [id, entry] : entries.members()) {
    if (!provider_id(id) || !seen.insert(id).second) return root.fail(": invalid, duplicate, or reserved provider id " + id);
    const auto found = std::find_if(merged.begin(), merged.end(), [&](const auto& p) { return p.id == id; });
    const bool fresh = found == merged.end();
    Provider p = fresh ? Provider{} : *found;
    if (fresh) p.id = p.label = id;
    if (!read_provider(p, Section(entry, "providers." + id, error), fresh)) return false;
    if (fresh) merged.push_back(std::move(p));
    else *found = std::move(p);
  }
  list = std::move(merged);  // malformed configuration never leaves a partially updated registry
  return true;
}

Value describe_provider(const Provider& p) {
  json::Array models;
  for (const ProviderModel& m : p.models) {
    Object model{{"id", m.id}, {"reasoning", m.reasoning}, {"images", m.images}};
    if (m.context_window) model.emplace_back("contextWindow", static_cast<double>(m.context_window));
    if (m.max_tokens) model.emplace_back("maxTokens", m.max_tokens);
    models.emplace_back(std::move(model));
  }
  Object entry{{"name", p.label}, {"api", std::string(api_name(p.api))}, {"baseUrl", std::string(kRelayOrigin)},
               {"requiresKey", false}, {"models", Value(std::move(models))}};
  if (p.api == Api::OpenAICompletions) entry.emplace_back("compat", compat_object(kCompletionsFields, p.completions));
  if (p.api == Api::AnthropicMessages) entry.emplace_back("compat", compat_object(kMessagesFields, p.messages));
  return Value(Object{{"providers", Value(Object{{p.id, Value(std::move(entry))}})}});
}

bool load_provider_config(std::vector<Provider>& list, std::string& error) {
  const char* override = std::getenv("SERANE_MODELS_FILE");
  const bool explicit_path = override && *override;
  const std::string path = expand_home(explicit_path ? override : "~/.serane/models.json");
  std::error_code ec;
  const bool exists = std::filesystem::exists(path, ec);
  if (!exists && !ec && !explicit_path) return true;
  if (ec || !exists) {
    error = "cannot read provider configuration " + path;
    return false;
  }
  std::string contents, parse_error;
  if (!read_small_file(path, contents, error)) return false;
  Value root;
  if (!json::try_parse(contents, root, &parse_error)) {
    error = path + ": invalid JSON: " + parse_error;
    return false;
  }
  if (!merge_provider_config(list, root, error)) {
    error = path + ": " + error;
    return false;
  }
  return true;
}

}  // namespace ax
