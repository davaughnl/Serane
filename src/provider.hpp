// The services ax can call directly, and how each one is signed in to.
#pragma once

#include <string>
#include <map>
#include <vector>

#include "api.hpp"
#include "catalog.hpp"
#include "json.hpp"

namespace ax {

struct Config;

struct ProviderModel {
  std::string id;
  int64_t context_window = 0;  // 0: use the built-in catalog, or learn from an API error
  int max_tokens = 0;         // 0: use Config's output limit
  bool reasoning = false;    // accepts reasoning_effort when the adapter enables it
  bool images = false;
};

struct Provider {
  std::string id, label;
  std::string key_env;        // "" for chatgpt or an unauthenticated local server
  std::string base_env;       // overrides base_url ("" if it can't be)
  std::string base_url;
  std::string models_url;     // "" for the API's usual /models address
  Api api = Api::AnthropicMessages;
  std::vector<ProviderModel> models;  // suggestions, the default first
  bool requires_key = true;
  CompletionsOptions completions;
  MessagesOptions messages;
  std::map<std::string, std::string> headers;  // literal values or $ENV references
  // openai-responses only: the API also takes requests over a WebSocket (OpenAI's WebSocket mode), which
  // pikachu then uses, falling back to HTTP if the upgrade is refused.
  bool websocket = false;
};

const std::vector<Provider>& providers();
// By id, or by the aliases codex (chatgpt) and grok (xai). Null if there is no such provider.
const Provider* find_provider(const std::string& id);
// The ones that are signed in, or need no key.
std::vector<const Provider*> ready_providers();
// How the user connected a provider.
enum class Connection { None, NotNeeded, Browser, Environment, SavedKey };
Connection connection(const Provider& p);
// Tries a key with the provider's model list. False with `error` if the provider refuses it. True if it can't be told,
// with why in `error`: some lists are public, and some keys may use models but not list them.
bool check_key(const Provider& p, const std::string& key, const Config& base, std::string& error);
// Why models.json couldn't be used, or "".
const std::string& provider_config_error();
const ProviderModel* find_provider_model(const std::string& provider, const std::string& model);
ModelInfo configured_model_info(const std::string& provider, const std::string& model);
// The output limit to request: `requested`, capped by the configured model's maxTokens, or, without one, by a
// quarter of its contextWindow, so that a small local model is never asked for more than it can hold.
// 0 if the model has neither, so the request should keep the API's own default where that is allowed.
int configured_output_limit(const std::string& provider, const std::string& model, int requested);
// Startup only, before agent threads: ACP may import PIKACHU_MODELS_FILE from the login shell.
void reload_providers();

// Applies ~/.pikachu/models.json (or PIKACHU_MODELS_FILE). No workspace settings or executable values.
// Exposed separately so validation can be tested without altering the process-wide registry.
bool merge_provider_config(std::vector<Provider>& list, const json::Value& config, std::string& error);
bool load_provider_config(std::vector<Provider>& list, std::string& error);

// Sets up cfg for a provider: `id`, else $PIKACHU_PROVIDER, else the one the user last chose, else Anthropic if it has
// a key, else the only one that is signed in. If none can be chosen, cfg.provider stays as it is. It never guesses between several, since that decides who gets the user's code.
// An empty `model` means $PIKACHU_MODEL or the provider's default.
// Without need_key, a provider with a public model list works without one.
bool set_provider(Config& cfg, const std::string& id, const std::string& model, std::string& error, bool need_key = true);

// Adds the credentials to a request's headers, refreshing a sign-in if it is about to expire or is `rejected`. `token`
// is the one used, for a provider that is signed in to.
bool add_credentials(const Config& cfg, const std::string& rejected, std::vector<std::string>& headers, std::string& token,
                     std::string& error);
// Where the provider lists its models.
std::string models_address(const Config& cfg);
// A models.json that describes the provider to a pikachu that reaches it through a relay: no keys, headers or addresses.
json::Value describe_provider(const Provider& p);

// The models the provider lists, one per line.
bool list_models(const Config& cfg, std::vector<std::string>& out, std::string& error, long timeout_ms = 30000);

// Every variable that holds a provider's key or token.
std::vector<std::string> provider_keys();
// Those variables and the ones that hold a provider's address.
std::vector<std::string> provider_variables();

}  // namespace ax
