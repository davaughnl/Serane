// Terminal notifications: serane finished, or needs an answer, while the user is elsewhere.
#pragma once

#include <functional>
#include <string>

namespace ax {

// OSC 9 where the terminal turns it into a desktop notification, a bell elsewhere. "" if $SERANE_NOTIFY is
// "off"; "bell" always rings.
std::string notification(const std::string& text, const std::function<const char*(const char*)>& env);
std::string notification(const std::string& text);

// How long without input means the user is away, where the terminal doesn't say.
constexpr double kAwaySeconds = 10;

}  // namespace ax
