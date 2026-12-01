// The services ax can call directly, and how each one is signed in to.
#pragma once

#include <string>
#include <vector>

#include "agent.hpp"

namespace ax {

struct Provider {
  const char* id;
  const char* label;
  const char* key_env;        // "" for chatgpt, which uses `ax login`
  const char* base_env;       // overrides base_url ("" if it can't be)
  const char* base_url;
  const char* models_url;     // "" for <base_url>/models
  bool responses;             // Responses API; otherwise the Messages API
  std::vector<const char*> models;  // suggestions, the default first
};

const std::vector<Provider>& providers();
// By id, or by the aliases codex (chatgpt) and grok (xai). Null if there is no such provider.
const Provider* find_provider(const std::string& id);

// Sets up cfg for a provider: `id`, else $AX_PROVIDER, else Anthropic if it has a key, else the only
// one that is signed in. It never guesses between several, since that decides who gets the user's code.
// An empty `model` means $AX_MODEL or the provider's default.
// Without need_key, a provider with a public model list works without one.
bool set_provider(Config& cfg, const std::string& id, const std::string& model, std::string& error, bool need_key = true);

// The models the provider lists, one per line.
bool list_models(const Config& cfg, std::vector<std::string>& out, std::string& error);

// Every variable that holds a provider's key or token.
std::vector<std::string> provider_keys();
// Those variables and the ones that hold a provider's address.
std::vector<std::string> provider_variables();

}  // namespace ax
