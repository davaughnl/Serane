#include "provider.hpp"

#include <cstdlib>
#include <algorithm>

#include "agent.hpp"
#include "chatgpt.hpp"
#include "credentials.hpp"
#include "defaults.hpp"
#include "http.hpp"
#include "relay.hpp"

namespace ax {

namespace {

const char* env(const std::string& k) {
  const char* v = k.empty() ? nullptr : std::getenv(k.c_str());
  return v && *v ? v : nullptr;
}

bool signed_in(const Provider& p) {
  const Connection c = connection(p);
  return c != Connection::None && c != Connection::NotNeeded;
}

}  // namespace

namespace {

struct Registry {
  std::vector<Provider> list = {
      {"anthropic", "Claude API", "ANTHROPIC_API_KEY", "ANTHROPIC_BASE_URL", "https://api.anthropic.com", "", Api::AnthropicMessages,
       {{"claude-opus-5-5"}, {"claude-sonnet-5-5"}, {"claude-haiku-5-5"}, {"claude-fable-5-2"}}},
      {"chatgpt", "ChatGPT plan", "", "", "https://api.openai.com/v1", "", Api::OpenAIResponses, {{"gpt-6.2-sol"}, {"gpt-6.2-astra"}}},
      {"openai", "OpenAI API", "OPENAI_API_KEY", "OPENAI_BASE_URL", "https://api.openai.com/v1", "", Api::OpenAIResponses,
       {{"gpt-6.2-sol"}, {"gpt-6.2-astra"}}},
      {"vercel", "Vercel AI Gateway", "AI_GATEWAY_API_KEY", "AI_GATEWAY_BASE_URL", "https://ai-gateway.vercel.sh/v1", "", Api::OpenAIResponses,
       {{"openai/gpt-6.2-sol"}, {"openai/gpt-6.2-astra"}, {"spacexai/grok-4.7"}, {"anthropic/claude-opus-5.5"}}},
      {"xai", "xAI API", "XAI_API_KEY", "XAI_BASE_URL", "https://api.x.ai/v1", "", Api::OpenAIResponses, {{"grok-4.7"}}},
      {"opencode", "OpenCode", "OPENCODE_API_KEY", "OPENCODE_BASE_URL", "https://opencode.ai/inference/openai/v1",
       "https://opencode.ai/inference/v1/models", Api::OpenAIResponses, {{"gpt-6.2-sol"}, {"gpt-6.2-astra"}, {"grok-4.7"}}},
      {"opencode-go", "OpenCode Go", "OPENCODE_API_KEY", "OPENCODE_BASE_URL", "https://opencode.ai/inference/go/openai/v1",
       "https://opencode.ai/inference/go/v1/models", Api::OpenAIResponses, {{"grok-4.7"}}},
      // Protocol and model limits verified against the providers' API documentation (December 2026).
      {"deepseek", "DeepSeek", "DEEPSEEK_API_KEY", "DEEPSEEK_BASE_URL", "https://api.deepseek.com", "", Api::OpenAICompletions,
       {{"deepseek-flash", 1000000, 384000, false, true}, {"deepseek-v4-pro", 1000000, 384000}},
       true, {"max_tokens", "system", true, false, true}},
      {"groq", "Groq", "GROQ_API_KEY", "GROQ_BASE_URL", "https://api.groq.com/openai/v1", "", Api::OpenAICompletions,
       {{"openai/gpt-oss-120b", 131072, 65536, true}, {"openai/gpt-oss-20b", 131072, 65536, true}},
       true, {"max_completion_tokens", "system", true, true, false}},
      {"cerebras", "Cerebras", "CEREBRAS_API_KEY", "CEREBRAS_BASE_URL", "https://api.cerebras.ai/v1", "", Api::OpenAICompletions,
       {{"inkling-2-small", 0, 0, true}}, true, {"max_tokens", "system", true, true, false}},
      // Chat Completions is Lyber's fully supported API (its Responses API is a stateless preview). Its models take
      // none, low, high, xhigh and max; Ergo always reasons at high, and Kimi's levels aren't documented.
      {"lyber", "Lyber", "LYBER_API_KEY", "LYBER_BASE_URL", "https://api.lyber.ai/v1", "", Api::OpenAICompletions,
       {{"deepseek-v4.1-flash-1214-abliterated", 0, 0, true, true}, {"kimi-k31-pro-abliterated"},
        {"cyberseek-1214", 0, 0, true}, {"qwen4-35b-a3b-abliterated", 0, 0, true, true}, {"ergo-abliterated"}},
       true, {"max_tokens", "system", true, true, false, {{"minimal", "low"}, {"medium", "high"}}}},
  };
  std::string error;
  std::vector<std::string> builtin_keys;
  Registry() {
    builtin_keys.push_back("ANTHROPIC_AUTH_TOKEN");
    for (const auto& p : list)
      if (!p.key_env.empty()) builtin_keys.push_back(p.key_env);
    for (auto& p : list) {
      if (p.id == "anthropic") p.messages.fallbacks = true;  // only Anthropic's own API offers them
      // OpenAI's own Responses API has a WebSocket mode; the ChatGPT plan signs in to the same API.
      if (p.id == "openai" || p.id == "chatgpt") p.websocket = true;
    }
    load_provider_config(list, error);
  }
};

Registry& registry() {
  static Registry value;
  return value;
}

}  // namespace

const std::vector<Provider>& providers() { return registry().list; }
void reload_providers() { registry() = Registry{}; }

const Provider* find_provider(const std::string& id) {
  const std::string name = id == "codex" ? "chatgpt" : id == "grok" ? "xai" : id;
  for (const Provider& p : providers())
    if (name == p.id) return &p;
  return nullptr;
}

std::vector<const Provider*> ready_providers() {
  std::vector<const Provider*> out;
  for (const Provider& p : providers())
    if (!p.requires_key || signed_in(p)) out.push_back(&p);
  return out;
}

const ProviderModel* find_provider_model(const std::string& provider, const std::string& model) {
  const Provider* p = find_provider(provider);
  if (p)
    for (const auto& m : p->models)
      if (m.id == model) return &m;
  return nullptr;
}

ModelInfo configured_model_info(const std::string& provider, const std::string& model) {
  ModelInfo info = model_info(provider, model);
  if (const auto* p = find_provider(provider); p) {
    if (p->api == Api::OpenAICompletions) {
      const auto window = info.context_window;
      info = ModelInfo{};  // Responses-only effort and caching fields never leak into another protocol
      info.context_window = window;
    } else if (p->api == Api::AnthropicMessages) {
      info = model_info("anthropic", model);
      if (p->id != "anthropic") {
        // Per-message effort is an Anthropic beta, and so is a warming request with no output.
        info.effort_updates = false;
        info.cache.input_price = 0;
        info.price = Price{};  // another provider's models aren't billed at Anthropic's prices
      }
      if (!p->messages.cache_control) info.cache.short_ttl = info.cache.long_ttl = 0;
    }
  }
  if (const auto* m = find_provider_model(provider, model); m && m->context_window) info.context_window = m->context_window;
  return info;
}

int configured_output_limit(const std::string& provider, const std::string& model, int requested) {
  const ProviderModel* m = find_provider_model(provider, model);
  if (!m) return 0;
  if (m->max_tokens) return std::min(requested, m->max_tokens);
  if (m->context_window) return static_cast<int>(std::min<int64_t>(requested, std::max<int64_t>(1, m->context_window / 4)));
  return 0;
}

std::vector<std::string> provider_keys() {
  std::vector<std::string> out = registry().builtin_keys;
  for (const Provider& p : providers()) {
    if (!p.key_env.empty()) out.push_back(p.key_env);
    for (const auto& [name, value] : p.headers)
      if (!value.empty() && value[0] == '$') out.push_back(value.substr(1));
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

std::vector<std::string> provider_variables() {
  std::vector<std::string> out = provider_keys();
  for (const Provider& p : providers())
    if (!p.base_env.empty()) out.push_back(p.base_env);
  out.push_back("PIKACHU_MODELS_FILE");
  return out;
}

Connection connection(const Provider& p) {
  if (relayed()) return p.id == relay_provider() ? Connection::Environment : Connection::None;
  if (p.id == "chatgpt") return chatgpt_signed_in() ? Connection::Browser : Connection::None;
  if (env(p.key_env) || (p.id == "anthropic" && env("ANTHROPIC_AUTH_TOKEN"))) return Connection::Environment;
  if (!saved_key(p.key_env).empty()) return Connection::SavedKey;
  return p.requires_key ? Connection::None : Connection::NotNeeded;
}

const std::string& provider_config_error() { return registry().error; }

namespace {
bool use_provider(Config& cfg, const Provider* p, const std::string& model, const std::string& new_key, std::string& error,
                  bool need_key);
}

bool check_key(const Provider& p, const std::string& key, const Config& base, std::string& error) {
  Config cfg = base;
  std::vector<std::string> models;
  if (!use_provider(cfg, &p, p.models[0].id, key, error, true)) return false;
  if (list_models(cfg, models, error, 15000)) return true;
  return error.rfind("HTTP 401", 0) != 0 && !g_cancel.load();
}

bool set_provider(Config& cfg, const std::string& id, const std::string& model, std::string& error, bool need_key) {
  if (!registry().error.empty()) { error = registry().error; return false; }
  std::string name = id;
  if (name.empty() && env("PIKACHU_PROVIDER")) name = env("PIKACHU_PROVIDER");
  const Provider* p = name.empty() ? nullptr : find_provider(name);
  std::string ids;
  for (const Provider& q : providers()) ids += (ids.empty() ? "" : ", ") + std::string(q.id);
  if (!name.empty() && !p) {
    error = "unknown provider " + name + " (choose from " + ids + ")";
    return false;
  }
  if (const Provider* last = p ? nullptr : find_provider(default_provider()); last && connection(*last) != Connection::None) p = last;
  if (!p && signed_in(providers()[0])) p = &providers()[0];
  if (!p) {
    std::string found;
    for (const Provider& q : providers()) {
      if (std::string(q.id) == "opencode-go" || !signed_in(q)) continue;  // it shares opencode's key
      found += (found.empty() ? "" : ", ") + std::string(q.id);
      p = &q;
    }
    if (found.find(',') != std::string::npos) {
      error = "more than one provider is set up (" + found + "); choose one with -p or PIKACHU_PROVIDER, or with /model in a session";
      return false;
    }
  }
  if (!p) {
    error = "no model provider is set up. Start pikachu without a prompt to connect one, run `pikachu login` to use a ChatGPT plan, or set ";
    for (const Provider& q : providers())
      if (!q.key_env.empty() && q.id != "opencode-go") error += q.key_env + ", ";
    error += "or use another agent's sign-in: pikachu -a codex, grok, opencode, claude";
    return false;
  }
  return use_provider(cfg, p, model, "", error, need_key);
}

namespace {
// `new_key`: one that isn't saved yet, or "".
bool use_provider(Config& cfg, const Provider* p, const std::string& model, const std::string& new_key, std::string& error,
                  bool need_key) {
  cfg.provider = p->id;
  cfg.api = p->api;
  cfg.completions = p->completions;
  cfg.messages = p->messages;
  cfg.provider_headers.clear();
  if (relayed()) {  // the relay adds the rest: the address, the headers and the credentials
    if (p->id != relay_provider()) {
      error = p->label + " isn't available here: `pikachu ssh` uses the provider it was started with";
      return false;
    }
    cfg.base_url = std::string(kRelayOrigin) + "/model";
    cfg.models_url = std::string(kRelayOrigin) + "/models";
    cfg.model = !model.empty() ? model : p->models[0].id;
    cfg.api_key.clear();
    cfg.auth_token.clear();
    cfg.get_token = nullptr;
    cfg.websocket = false;
    return true;
  }
  cfg.websocket = cfg.websocket_wanted && p->api == Api::OpenAIResponses && p->websocket;
  for (const auto& [name, value] : p->headers) {
    const char* from_env = !value.empty() && value[0] == '$' ? env(value.substr(1)) : nullptr;
    if (!value.empty() && value[0] == '$' && !from_env) {
      error = "set " + value.substr(1) + " for " + p->label + "'s " + name + " header";
      return false;
    }
    const std::string resolved = from_env ? from_env : value;
    if (resolved.find_first_of("\r\n") != std::string::npos || resolved.find('\0') != std::string::npos) {
      error = "invalid header value for " + p->label + "'s " + name + " header";
      return false;
    }
    cfg.provider_headers.push_back(name + ": " + resolved);
  }
  cfg.base_url = p->base_url;
  cfg.models_url = p->models_url;
  if (const char* u = env(p->base_env)) {
    cfg.base_url = u;
    cfg.models_url.clear();
    while (!cfg.base_url.empty() && cfg.base_url.back() == '/') cfg.base_url.pop_back();
  }
  cfg.model = !model.empty() ? model : env("PIKACHU_MODEL") ? env("PIKACHU_MODEL") : p->models[0].id;
  cfg.api_key.clear();
  cfg.auth_token.clear();
  cfg.get_token = nullptr;
  if (cfg.provider == "chatgpt") {
    cfg.base_url = chatgpt_base_url();
    cfg.get_token = chatgpt_token;
    if (!chatgpt_signed_in()) {
      error = "not signed in to ChatGPT; run `pikachu login`";
      return false;
    }
    return true;
  }
  if (!new_key.empty()) cfg.api_key = new_key;
  else if (const char* k = env(p->key_env)) cfg.api_key = k;
  else if (const char* t = cfg.provider == "anthropic" ? env("ANTHROPIC_AUTH_TOKEN") : nullptr) cfg.auth_token = t;
  else cfg.api_key = saved_key(p->key_env);
  const bool public_list = cfg.provider == "vercel" || cfg.provider.rfind("opencode", 0) == 0;
  const std::string& key = cfg.api_key.empty() ? cfg.auth_token : cfg.api_key;
  if (key.find_first_of("\r\n") != std::string::npos || key.find('\0') != std::string::npos) {
    error = "invalid API credential for " + p->label;
    return false;
  }
  if (p->requires_key && cfg.api_key.empty() && cfg.auth_token.empty() && (need_key || !public_list)) {
    error = std::string("set ") + p->key_env + " to use " + p->label + ", or add its key with /login in a session";
    return false;
  }
  return true;
}
}  // namespace

bool add_credentials(const Config& cfg, const std::string& rejected, std::vector<std::string>& headers, std::string& token,
                     std::string& error) {
  if (cfg.get_token) {
    if (!cfg.get_token(token, error, rejected)) return false;
    headers.push_back("authorization: Bearer " + token);
  } else if (!cfg.api_key.empty()) {
    headers.push_back((cfg.api == Api::AnthropicMessages ? "x-api-key: " : "authorization: Bearer ") + cfg.api_key);
  } else if (!cfg.auth_token.empty()) {
    headers.push_back("authorization: Bearer " + cfg.auth_token);
    const std::string name = "anthropic-beta: ", beta = "oauth-2025-04-20";
    for (std::string& h : headers)
      if (h.rfind(name, 0) == 0) return h += "," + beta, true;
    headers.push_back(name + beta);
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

  if (v["models"].is_array()) {  // a ChatGPT plan's list
    for (const json::Value& m : v["models"].items())
      if (m["visibility"].as_str() == "list") out.push_back(m["slug"].as_str());
    return true;
  }
  for (const json::Value& m : v["data"].items()) {
    const std::string& type = m["type"].as_str();
    // OpenAI's own list shape marks every entry type "model"; models.dev-style
    // lists say "language" or "chat". Accept both, skip the rest (images, ...).
    if (cfg.api != Api::AnthropicMessages && !type.empty() && type != "language" && type != "chat" &&
        type != "model")
      continue;
    if (m["tags"].is_array()) {
      bool tools = false;
      for (const json::Value& t : m["tags"].items()) tools = tools || t.as_str() == "tool-use";
      if (!tools) continue;
    }
    const bool translated = m["api"].is_object() && !m["api"].find("responses");
    out.push_back(m["id"].as_str() + (translated ? "  (translated from " + m["recommended_api"].as_str() + ")" : ""));
  }
  return true;
}

}  // namespace ax
