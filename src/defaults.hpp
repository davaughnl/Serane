#pragma once
#include <string>

namespace ax {
struct Config;
// Defaults are per provider; explicitly supplied startup options take precedence.
void apply_defaults(Config& cfg, bool model_set, bool effort_set);
bool save_default(const std::string& provider, const std::string& key, const std::string& value, std::string& error);
}
