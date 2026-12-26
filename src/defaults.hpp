// Saved choices of provider, model and effort (~/.serane/defaults.json).
#pragma once

#include <string>

namespace ax {

struct Config;
// Defaults are per provider; options given at startup take precedence.
void apply_defaults(Config& cfg, bool model_set, bool effort_set);
// The provider the user last chose, for sessions that don't name one. "" if there is none.
std::string default_provider();
bool save_default_provider(const std::string& provider, std::string& error);
bool save_default(const std::string& provider, const std::string& key, const std::string& value, std::string& error);

}  // namespace ax
