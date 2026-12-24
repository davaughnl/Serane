// API keys the user gave pikachu with /login, in ~/.pikachu/keys.json, readable only by the user. They are kept by the
// name of the variable they stand in for, such as OPENAI_API_KEY: the variable wins if both are set, and providers
// that share a variable share the key. They are never put in the environment, so commands don't get them.
#pragma once

#include <string>

namespace ax {

// "" if there is none.
std::string saved_key(const std::string& variable);
// An empty key forgets it.
bool save_key(const std::string& variable, const std::string& key, std::string& error);

}  // namespace ax
