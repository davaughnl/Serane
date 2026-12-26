#include "provider.hpp"

#include <algorithm>
#include <cstdlib>
#include <utility>

#include "agent.hpp"
#include "chatgpt.hpp"
#include "credentials.hpp"
#include "defaults.hpp"
#include "http.hpp"
#include "relay.hpp"

namespace ax {

namespace {

constexpr long kKeyCheckMs = 15000;
constexpr const char* kAnthropicKeyToken = "ANTHROPIC_AUTH_TOKEN";

// ---- the built-in providers ----

using Models = std::vector<ProviderModel>;

// A provider whose key and address variables are <env>_API_KEY and <env>_BASE_URL.
Provider service(const char* id, const char* label, const std::string& env, const char* url, Api api, Models models) {
  Provider p;
  p.id = id;
  p.label = label;
  p.key_env = env + "_API_KEY";
  p.base_env = env + "_BASE_URL";
  p.base_url = url;
  p.api = api;
  p.models = std::move(models);
  return p;
}

Provider responses(const char* id, const char* label, const std::string& env, const char* url, Models models,
                   const char* models_url = "") {
  Provider p = service(id, label, env, url, Api::OpenAIResponses, std::move(models));
  p.models_url = models_url;
  return p;
}

Provider completions(const char* id, const char* label, const std::string& env, const char* url,
                     CompletionsOptions options, Models models) {
  Provider p = service(id, label, env, url, Api::OpenAICompletions, std::move(models));
  p.completions = std::move(options);
  return p;
}

Provider anthropic() {
  Provider p = service("anthropic", "Claude API", "ANTHROPIC", "https://api.anthropic.com", Api::AnthropicMessages,
                       {{"claude-opus-5-5"}, {"claude-sonnet-5-5"}, {"claude-haiku-5-5"}, {"claude-fable-5-2"}});
  p.messages.fallbacks = true;  // only Anthropic's own API offers them
  return p;
}

// Signed in to in a browser, so it has no variables.
Provider chatgpt() {
  Provider p;
  p.id = "chatgpt";
  p.label = "ChatGPT plan";
  p.base_url = "https://api.openai.com/v1";
  p.api = Api::OpenAIResponses;
  p.models = {{"gpt-6.2-sol"}, {"gpt-6.2-astra"}};
  p.websocket = true;  // the same API as OpenAI's, which has a WebSocket mode
  return p;
}

Provider openai() {
  Provider p = responses("openai", "OpenAI API", "OPENAI", "https://api.openai.com/v1",
                         {{"gpt-6.2-sol"}, {"gpt-6.2-astra"}});
  p.websocket = true;
  return p;
}

std::vector<Provider> builtins() {
  return {
      anthropic(),
      chatgpt(),
      openai(),
      responses("vercel", "Vercel AI Gateway", "AI_GATEWAY", "https://ai-gateway.vercel.sh/v1",
                {{"openai/gpt-6.2-sol"}, {"openai/gpt-6.2-astra"}, {"spacexai/grok-4.7"}, {"anthropic/claude-opus-5.5"}}),
      responses("xai", "xAI API", "XAI", "https://api.x.ai/v1", {{"grok-4.7"}}),
      responses("opencode", "OpenCode", "OPENCODE", "https://opencode.ai/inference/openai/v1",
                {{"gpt-6.2-sol"}, {"gpt-6.2-astra"}, {"grok-4.7"}}, "https://opencode.ai/inference/v1/models"),
      responses("opencode-go", "OpenCode Go", "OPENCODE", "https://opencode.ai/inference/go/openai/v1",
                {{"grok-4.7"}}, "https://opencode.ai/inference/go/v1/models"),
      // Protocol and model limits verified against the providers' API documentation (December 2026).
      completions("deepseek", "DeepSeek", "DEEPSEEK", "https://api.deepseek.com",
                  {"max_tokens", "system", true, false, true},
                  {{"deepseek-flash", 1000000, 384000, false, true}, {"deepseek-v4-pro", 1000000, 384000}}),
      completions("groq", "Groq", "GROQ", "https://api.groq.com/openai/v1",
                  {"max_completion_tokens", "system", true, true, false},
                  {{"openai/gpt-oss-120b", 131072, 65536, true}, {"openai/gpt-oss-20b", 131072, 65536, true}}),
      completions("cerebras", "Cerebras", "CEREBRAS", "https://api.cerebras.ai/v1",
                  {"max_tokens", "system", true, true, false}, {{"inkling-2-small", 0, 0, true}}),
      // Chat Completions is Lyber's fully supported API (its Responses API is a stateless preview). Its models take
      // none, low, high, xhigh and max; Ergo always reasons at high, and Kimi's levels aren't documented.
      completions("lyber", "Lyber", "LYBER", "https://api.lyber.ai/v1",
                  {"max_tokens", "system", true, true, false, {{"minimal", "low"}, {"medium", "high"}}},
                  {{"deepseek-v4.1-flash-1214-abliterated", 0, 0, true, true},
                   {"kimi-k31-pro-abliterated"},
                   {"cyberseek-1214", 0, 0, true},
                   {"qwen4-35b-a3b-abliterated", 0, 0, true, true},
                   {"ergo-abliterated"}}),
  };
}

// The built-in providers as models.json changes them.
struct Registry {
  std::vector<Provider> list = builtins();
  std::string error;
  std::vector<std::string> builtin_keys{kAnthropicKeyToken};

  Registry() {
    for (const Provider& p : list)
      if (!p.key_env.empty()) builtin_keys.push_back(p.key_env);
    load_provider_config(list, error);
  }
};

Registry& registry() {
  static Registry value;
  return value;
}

// ---- small helpers ----

const char* env(const std::string& k) {
  const char* v = k.empty() ? nullptr : std::getenv(k.c_str());
  return v && *v ? v : nullptr;
}

bool signed_in(const Provider& p) {
  const Connection c = connection(p);
  return c != Connection::None && c != Connection::NotNeeded;
}

// Nothing that could end a header line early.
bool header_safe(const std::string& value) { return value.find_first_of(std::string_view("\r\n\0", 3)) == std::string::npos; }

std::string comma_list(const std::vector<std::string>& items) {
  std::string out;
  for (const std::string& item : items) out += (out.empty() ? "" : ", ") + item;
  return out;
}

// The variable a header's value refers to, or "".
std::string header_variable(const std::string& value) {
  return !value.empty() && value[0] == '$' ? value.substr(1) : "";
}

// ---- setting up a Config for a provider ----

// Through a relay, which adds the address, the headers and the credentials.
bool use_relay(Config& cfg, const Provider& p, const std::string& model, std::string& error) {
  if (p.id != relay_provider()) {
    error = p.label + " isn't available here: `serane ssh` uses the provider it was started with";
    return false;
  }
  cfg.base_url = std::string(kRelayOrigin) + "/model";
  cfg.models_url = std::string(kRelayOrigin) + "/models";
  cfg.model = !model.empty() ? model : p.models[0].id;
  cfg.websocket = false;
  return true;
}

bool add_headers(Config& cfg, const Provider& p, std::string& error) {
  for (const auto& [name, value] : p.headers) {
    const bool reference = !value.empty() && value[0] == '$';
    const char* from_env = reference ? env(header_variable(value)) : nullptr;
    if (reference && !from_env) {
      error = "set " + header_variable(value) + " for " + p.label + "'s " + name + " header";
      return false;
    }
    const std::string resolved = from_env ? from_env : value;
    if (!header_safe(resolved)) {
      error = "invalid header value for " + p.label + "'s " + name + " header";
      return false;
    }
    cfg.provider_headers.push_back(name + ": " + resolved);
  }
  return true;
}

void set_address(Config& cfg, const Provider& p) {
  cfg.base_url = p.base_url;
  cfg.models_url = p.models_url;
  const char* elsewhere = env(p.base_env);
  if (!elsewhere) return;
  cfg.base_url = elsewhere;
  cfg.models_url.clear();
  while (!cfg.base_url.empty() && cfg.base_url.back() == '/') cfg.base_url.pop_back();
}

bool use_chatgpt(Config& cfg, std::string& error) {
  cfg.base_url = chatgpt_base_url();
  cfg.get_token = chatgpt_token;
  if (chatgpt_signed_in()) return true;
  error = "not signed in to ChatGPT; run `serane login`";
  return false;
}

// `new_key`: one that isn't saved yet, or "".
bool set_key(Config& cfg, const Provider& p, const std::string& new_key, bool need_key, std::string& error) {
  const char* token = p.id == "anthropic" ? env(kAnthropicKeyToken) : nullptr;
  if (!new_key.empty()) cfg.api_key = new_key;
  else if (const char* key = env(p.key_env)) cfg.api_key = key;
  else if (token) cfg.auth_token = token;
  else cfg.api_key = saved_key(p.key_env);

  if (!header_safe(cfg.api_key.empty() ? cfg.auth_token : cfg.api_key)) {
    error = "invalid API credential for " + p.label;
    return false;
  }
  const bool public_list = p.id == "vercel" || p.id.rfind("opencode", 0) == 0;
  const bool missing = cfg.api_key.empty() && cfg.auth_token.empty();
  if (p.requires_key && missing && (need_key || !public_list)) {
    error = "set " + p.key_env + " to use " + p.label + ", or add its key with /login in a session";
    return false;
  }
  return true;
}

bool use_provider(Config& cfg, const Provider& p, const std::string& model, const std::string& new_key, std::string& error,
                  bool need_key) {
  cfg.provider = p.id;
  cfg.api = p.api;
  cfg.completions = p.completions;
  cfg.messages = p.messages;
  cfg.provider_headers.clear();
  cfg.api_key.clear();
  cfg.auth_token.clear();
  cfg.get_token = nullptr;
  if (relayed()) return use_relay(cfg, p, model, error);

  cfg.websocket = cfg.websocket_wanted && p.api == Api::OpenAIResponses && p.websocket;
  if (!add_headers(cfg, p, error)) return false;
  set_address(cfg, p);
  const char* env_model = env("SERANE_MODEL");
  cfg.model = !model.empty() ? model : env_model ? env_model : p.models[0].id;
  return p.id == "chatgpt" ? use_chatgpt(cfg, error) : set_key(cfg, p, new_key, need_key, error);
}

// ---- choosing a provider nobody named ----

std::string nothing_set_up() {
  std::string out =
      "no model provider is set up. Start serane without a prompt to connect one, run `serane login` to use a ChatGPT plan, or set ";
  for (const Provider& p : providers())
    if (!p.key_env.empty() && p.id != "opencode-go") out += p.key_env + ", ";
  return out + "or use another agent's sign-in: serane -a codex, grok, opencode, claude";
}

// The one the user last chose, else Anthropic, else the only one signed in to. Null with `error` if it can't say.
const Provider* pick_provider(std::string& error) {
  if (const Provider* last = find_provider(default_provider()); last && connection(*last) != Connection::None) return last;
  if (signed_in(providers()[0])) return &providers()[0];

  const Provider* only = nullptr;
  std::vector<std::string> found;
  for (const Provider& p : providers()) {
    if (p.id == "opencode-go" || !signed_in(p)) continue;  // it shares opencode's key
    found.push_back(p.id);
    only = &p;
  }
  if (found.size() > 1)
    error = "more than one provider is set up (" + comma_list(found) +
            "); choose one with -s or SERANE_PROVIDER, or with /model in a session";
  else if (!only)
    error = nothing_set_up();
  else
    return only;
  return nullptr;
}

const Provider* named_provider(const std::string& name, std::string& error) {
  if (const Provider* p = find_provider(name)) return p;
  std::vector<std::string> ids;
  for (const Provider& q : providers()) ids.push_back(q.id);
  error = "unknown provider " + name + " (choose from " + comma_list(ids) + ")";
  return nullptr;
}

// ---- what a model can do ----

// What the catalog says about a model, less what doesn't hold for this provider's protocol.
ModelInfo info_through(const Provider& p, const std::string& model, const ModelInfo& own) {
  if (p.api == Api::OpenAICompletions) {
    ModelInfo info;  // Responses-only effort and caching fields never leak into another protocol
    info.context_window = own.context_window;
    return info;
  }
  if (p.api != Api::AnthropicMessages) return own;
  ModelInfo info = model_info("anthropic", model);
  if (p.id != "anthropic") {
    // Per-message effort is an Anthropic beta, and so is a warming request with no output.
    info.effort_updates = false;
    info.cache.input_price = 0;
    info.price = Price{};  // another provider's models aren't billed at Anthropic's prices
  }
  if (!p.messages.cache_control) info.cache.short_ttl = info.cache.long_ttl = 0;
  return info;
}

// ---- the list of models ----

// Whether an entry of an API's list is a model serane can use.
bool usable_model(const json::Value& m, Api api) {
  // OpenAI's own list shape marks every entry type "model"; models.dev-style
  // lists say "language" or "chat". Accept both, skip the rest (images, ...).
  const std::string& type = m["type"].as_str();
  if (api != Api::AnthropicMessages && !type.empty() && type != "language" && type != "chat" && type != "model")
    return false;
  // Groq lists speech, transcription and classifier models too: ones that answer in no text, or hold too little for
  // serane's own instructions and tools.
  if (const json::Value& out = m["output_modalities"]; out.is_array() &&
      std::none_of(out.items().begin(), out.items().end(), [](const json::Value& k) { return k.as_str() == "text"; }))
    return false;
  if (const double window = m["context_window"].as_num(); window > 0 && window < 16000) return false;
  if (m["id"].as_str().find("guard") != std::string::npos) return false;  // moderation models
  if (!m["tags"].is_array()) return true;
  const auto& tags = m["tags"].items();
  return std::any_of(tags.begin(), tags.end(), [](const json::Value& t) { return t.as_str() == "tool-use"; });
}

void read_model_list(const json::Value& list, Api api, std::vector<std::string>& out) {
  if (list["models"].is_array()) {  // a ChatGPT plan's list
    for (const json::Value& m : list["models"].items())
      if (m["visibility"].as_str() == "list") out.push_back(m["slug"].as_str());
    return;
  }
  for (const json::Value& m : list["data"].items()) {
    if (!usable_model(m, api)) continue;
    std::string line = m["id"].as_str();
    if (m["api"].is_object() && !m["api"].find("responses"))
      line += "  (translated from " + m["recommended_api"].as_str() + ")";
    out.push_back(std::move(line));
  }
}

}  // namespace

const std::vector<Provider>& providers() { return registry().list; }
void reload_providers() { registry() = Registry{}; }
const std::string& provider_config_error() { return registry().error; }

const Provider* find_provider(const std::string& id) {
  const std::string name = id == "codex" ? "chatgpt" : id == "grok" ? "xai" : id;
  const auto& all = providers();
  const auto it = std::find_if(all.begin(), all.end(), [&](const Provider& p) { return p.id == name; });
  return it == all.end() ? nullptr : &*it;
}

std::vector<const Provider*> ready_providers() {
  std::vector<const Provider*> out;
  for (const Provider& p : providers())
    if (!p.requires_key || signed_in(p)) out.push_back(&p);
  return out;
}

const ProviderModel* find_provider_model(const std::string& provider, const std::string& model) {
  const Provider* p = find_provider(provider);
  if (!p) return nullptr;
  const auto it = std::find_if(p->models.begin(), p->models.end(), [&](const ProviderModel& m) { return m.id == model; });
  return it == p->models.end() ? nullptr : &*it;
}

ModelInfo configured_model_info(const std::string& provider, const std::string& model) {
  ModelInfo info = model_info(provider, model);
  if (const Provider* p = find_provider(provider)) info = info_through(*p, model, info);
  if (const auto* m = find_provider_model(provider, model); m && m->context_window) info.context_window = m->context_window;
  return info;
}

int configured_output_limit(const std::string& provider, const std::string& model, int requested) {
  const ProviderModel* m = find_provider_model(provider, model);
  if (!m) return 0;
  if (m->max_tokens) return std::min(requested, m->max_tokens);
  if (!m->context_window) return 0;
  const int64_t quarter = std::max<int64_t>(1, m->context_window / 4);
  return static_cast<int>(std::min<int64_t>(requested, quarter));
}

std::vector<std::string> provider_keys() {
  std::vector<std::string> out = registry().builtin_keys;
  for (const Provider& p : providers()) {
    if (!p.key_env.empty()) out.push_back(p.key_env);
    for (const auto& [name, value] : p.headers)
      if (!value.empty() && value[0] == '$') out.push_back(header_variable(value));
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

std::vector<std::string> provider_variables() {
  std::vector<std::string> out = provider_keys();
  for (const Provider& p : providers())
    if (!p.base_env.empty()) out.push_back(p.base_env);
  out.push_back("SERANE_MODELS_FILE");
  return out;
}

Connection connection(const Provider& p) {
  if (relayed()) return p.id == relay_provider() ? Connection::Environment : Connection::None;
  if (p.id == "chatgpt") return chatgpt_signed_in() ? Connection::Browser : Connection::None;
  if (env(p.key_env) || (p.id == "anthropic" && env(kAnthropicKeyToken))) return Connection::Environment;
  if (!saved_key(p.key_env).empty()) return Connection::SavedKey;
  return p.requires_key ? Connection::None : Connection::NotNeeded;
}

bool check_key(const Provider& p, const std::string& key, const Config& base, std::string& error) {
  Config cfg = base;
  std::vector<std::string> models;
  if (!use_provider(cfg, p, p.models[0].id, key, error, true)) return false;
  if (list_models(cfg, models, error, kKeyCheckMs)) return true;
  return error.rfind("HTTP 401", 0) != 0 && !g_cancel.load();
}

bool set_provider(Config& cfg, const std::string& id, const std::string& model, std::string& error, bool need_key) {
  if (!registry().error.empty()) {
    error = registry().error;
    return false;
  }
  const char* from_env = id.empty() ? env("SERANE_PROVIDER") : nullptr;
  const std::string name = from_env ? from_env : id;
  const Provider* p = name.empty() ? pick_provider(error) : named_provider(name, error);
  return p && use_provider(cfg, *p, model, "", error, need_key);
}

bool add_credentials(const Config& cfg, const std::string& rejected, std::vector<std::string>& headers, std::string& token,
                     std::string& error) {
  const auto bearer = [&](const std::string& secret) { headers.push_back("authorization: Bearer " + secret); };
  if (cfg.get_token) {
    if (!cfg.get_token(token, error, rejected)) return false;
    bearer(token);
  } else if (!cfg.api_key.empty()) {
    if (cfg.api == Api::AnthropicMessages) headers.push_back("x-api-key: " + cfg.api_key);
    else bearer(cfg.api_key);
  } else if (!cfg.auth_token.empty()) {
    bearer(cfg.auth_token);
    // An OAuth token needs its beta named, along with any others.
    const std::string name = "anthropic-beta: ", beta = "oauth-2025-04-20";
    const auto betas = std::find_if(headers.begin(), headers.end(), [&](const std::string& h) { return h.rfind(name, 0) == 0; });
    if (betas != headers.end()) *betas += "," + beta;
    else headers.push_back(name + beta);
  }
  return true;
}

std::string models_address(const Config& cfg) {
  if (!cfg.models_url.empty()) return cfg.models_url;
  return cfg.base_url + (cfg.api == Api::AnthropicMessages ? "/v1/models?limit=1000" : "/models");
}

bool list_models(const Config& cfg, std::vector<std::string>& out, std::string& error, long timeout_ms) {
  std::vector<std::string> headers = cfg.provider_headers;
  std::string token;
  if (cfg.api == Api::AnthropicMessages) headers.push_back("anthropic-version: 2026-10-21");
  if (!add_credentials(cfg, "", headers, token, error)) return false;
  HttpClient http;
  std::string body;
  const HttpResult r = http.fetch(models_address(cfg), headers, nullptr, body, g_cancel, timeout_ms);
  json::Value v;
  if (r.aborted) error = "interrupted";
  else if (!r.error.empty()) error = "network error: " + r.error;
  else if (r.status != 200) error = "HTTP " + std::to_string(r.status) + " " + api_error_text(r.error_body);
  else if (!json::try_parse(body, v)) error = "the model list isn't valid JSON";
  if (!error.empty()) return false;
  read_model_list(v, cfg.api, out);
  return true;
}

}  // namespace ax
