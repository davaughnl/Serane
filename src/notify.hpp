// Tells the user, through their terminal, that pikachu has finished or needs an answer while they are elsewhere.
#pragma once

#include <functional>
#include <string>

namespace ax {

// What to write to the terminal for a notification: OSC 9 where the terminal turns that into a desktop one, and
// a bell elsewhere. "" if $PIKACHU_NOTIFY is off; "bell" always rings. `env` looks up environment variables.
std::string notification(const std::string& text, const std::function<const char*(const char*)>& env);
std::string notification(const std::string& text);

// How long the user has to have been quiet to be taken as away, where the terminal doesn't say.
constexpr double kAwaySeconds = 10;

}  // namespace ax
