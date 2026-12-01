#include "provider.hpp"

#include <cstdlib>

#include "chatgpt.hpp"
#include "http.hpp"

namespace ax {

namespace {

const char* env(const char* k) {
  const char* v = *k ? std::getenv(k) : nullptr;
  return v && *v ? v : nullptr;
}

bool signed_in(const Provider& p) {
  if (std::string(p.id) == "chatgpt") return chatgpt_signed_in();
  return env(p.key_env) || (std::string(p.id) == "anthropic" && env("ANTHROPIC_AUTH_TOKEN"));
}

}  // namespace

const std::vector<Provider>& providers() {
  static const std::vector<Provider> list = {
      {"anthropic", "Claude API", "ANTHROPIC_API_KEY", "ANTHROPIC_BASE_URL", "https://api.anthropic.com", "", false,
       {"claude-opus-5-5", "claude-sonnet-5-5", "claude-haiku-5-5", "claude-fable-5-2"}},
      {"chatgpt", "ChatGPT plan", "", "", "https://api.openai.com/v1", "", true, {"gpt-6.2-sol", "gpt-6.2-astra"}},
      {"openai", "OpenAI API", "OPENAI_API_KEY", "OPENAI_BASE_URL", "https://api.openai.com/v1", "", true,
       {"gpt-6.2-sol", "gpt-6.2-astra"}},
      {"vercel", "Vercel AI Gateway", "AI_GATEWAY_API_KEY", "AI_GATEWAY_BASE_URL", "https://ai-gateway.vercel.sh/v1", "", true,
       {"openai/gpt-6.2-sol", "openai/gpt-6.2-astra", "spacexai/grok-4.7", "anthropic/claude-opus-5.5"}},
      {"xai", "xAI API", "XAI_API_KEY", "XAI_BASE_URL", "https://api.x.ai/v1", "", true, {"grok-4.7"}},
      {"opencode", "OpenCode", "OPENCODE_API_KEY", "OPENCODE_BASE_URL", "https://opencode.ai/inference/openai/v1",
       "https://opencode.ai/inference/v1/models", true, {"gpt-6.2-sol", "gpt-6.2-astra", "grok-4.7"}},
      {"opencode-go", "OpenCode Go", "OPENCODE_API_KEY", "OPENCODE_BASE_URL", "https://opencode.ai/inference/go/openai/v1",
       "https://opencode.ai/inference/go/v1/models", true, {"grok-4.7"}},
  };
  return list;
}

const Provider* find_provider(const std::string& id) {
  const std::string name = id == "codex" ? "chatgpt" : id == "grok" ? "xai" : id;
  for (const Provider& p : providers())
    if (name == p.id) return &p;
  return nullptr;
}

std::vector<std::string> provider_keys() {
  std::vector<std::string> out = {"ANTHROPIC_AUTH_TOKEN"};
  for (const Provider& p : providers())
    if (*p.key_env) out.push_back(p.key_env);
  return out;
}

std::vector<std::string> provider_variables() {
  std::vector<std::string> out = provider_keys();
  for (const Provider& p : providers())
    if (*p.base_env) out.push_back(p.base_env);
  return out;
}

bool set_provider(Config& cfg, const std::string& id, const std::string& model, std::string& error, bool need_key) {
  std::string name = id;
  if (name.empty() && env("AX_PROVIDER")) name = env("AX_PROVIDER");
  const Provider* p = name.empty() ? nullptr : find_provider(name);
  std::string ids;
  for (const Provider& q : providers()) ids += (ids.empty() ? "" : ", ") + std::string(q.id);
  if (!name.empty() && !p) {
    error = "unknown provider " + name + " (choose from " + ids + ")";
    return false;
  }
  if (!p && signed_in(providers()[0])) p = &providers()[0];
  if (!p) {
    std::string found;
    for (const Provider& q : providers()) {
      if (std::string(q.id) == "opencode-go" || !signed_in(q)) continue;  // it shares opencode's key
      found += (found.empty() ? "" : ", ") + std::string(q.id);
      p = &q;
    }
    if (found.find(',') != std::string::npos) {
      error = "more than one provider is set up (" + found + "); choose one with -p or AX_PROVIDER";
      return false;
    }
  }
  if (!p) {
    error = "no model provider is set up. Run `ax login` to use a ChatGPT plan, or set ";
    for (const Provider& q : providers())
      if (*q.key_env && std::string(q.id) != "opencode-go") error += std::string(q.key_env) + ", ";
    error += "or use another agent's sign-in: ax -a codex, grok, opencode, claude";
    return false;
  }

  cfg.provider = p->id;
  cfg.responses = p->responses;
  cfg.base_url = p->base_url;
  cfg.models_url = p->models_url;
  if (const char* u = env(p->base_env)) {
    cfg.base_url = u;
    cfg.models_url.clear();
    while (!cfg.base_url.empty() && cfg.base_url.back() == '/') cfg.base_url.pop_back();
  }
  cfg.model = !model.empty() ? model : env("AX_MODEL") ? env("AX_MODEL") : p->models[0];
  cfg.api_key.clear();
  cfg.auth_token.clear();
  cfg.get_token = nullptr;
  if (cfg.provider == "chatgpt") {
    cfg.base_url = chatgpt_base_url();
    cfg.get_token = chatgpt_token;
    if (!chatgpt_signed_in()) {
      error = "not signed in to ChatGPT; run `ax login`";
      return false;
    }
    return true;
  }
  if (const char* k = env(p->key_env)) cfg.api_key = k;
  else if (const char* t = cfg.provider == "anthropic" ? env("ANTHROPIC_AUTH_TOKEN") : nullptr) cfg.auth_token = t;
  const bool public_list = cfg.provider == "vercel" || cfg.provider.rfind("opencode", 0) == 0;
  if (cfg.api_key.empty() && cfg.auth_token.empty() && (need_key || !public_list)) {
    error = std::string("set ") + p->key_env + " to use " + p->label;
    return false;
  }
  return true;
}

bool list_models(const Config& cfg, std::vector<std::string>& out, std::string& error) {
  std::vector<std::string> headers;
  if (cfg.get_token) {
    std::string token;
    if (!cfg.get_token(token, error, "")) return false;
    headers.push_back("authorization: Bearer " + token);
  } else if (!cfg.responses) {
    headers.push_back("anthropic-version: 2026-10-21");
    headers.push_back(cfg.api_key.empty() ? "authorization: Bearer " + cfg.auth_token : "x-api-key: " + cfg.api_key);
    if (cfg.api_key.empty()) headers.push_back("anthropic-beta: oauth-2025-04-20");
  } else if (!cfg.api_key.empty()) {
    headers.push_back("authorization: Bearer " + cfg.api_key);
  }
  const std::string url = !cfg.models_url.empty() ? cfg.models_url
                          : cfg.responses         ? cfg.base_url + "/models"
                                                  : cfg.base_url + "/v1/models?limit=1000";
  HttpClient http;
  std::string body;
  const HttpResult r = http.fetch(url, headers, nullptr, body, g_cancel, 30000);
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
    if (cfg.responses && !type.empty() && type != "language" && type != "chat") continue;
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
