// API keys the user gave serane with /login, in ~/.serane/keys.json, readable only by the user. They are kept by the
// name of the variable they stand in for, such as OPENAI_API_KEY: the variable wins if both are set, and providers
// that share a variable share the key. They are never put in the environment, so commands don't get them.
#pragma once

#include <string>

namespace ax {

// "" if there is none.
std::string saved_key(const std::string& variable);
// An empty key forgets it.
bool save_key(const std::string& variable, const std::string& key, std::string& error);

// Creates the file, or takes it as it is, readable only by the user. write_all() keeps those permissions.
bool make_private(const std::string& path, std::string& error);

}  // namespace ax
