#include "notify.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <string_view>

namespace ax {
namespace {

// Terminals that show OSC 9 as a desktop notification.
bool shows_desktop_notifications(std::string_view program, std::string_view term, bool kitty_window) {
  constexpr std::array<std::string_view, 3> kPrograms{"iTerm.app", "ghostty", "WezTerm"};
  return kitty_window || term == "xterm-kitty" || term == "xterm-ghostty" ||
         std::find(kPrograms.begin(), kPrograms.end(), program) != kPrograms.end();
}

std::string osc9(std::string text) {
  // Control characters could end the sequence and start another.
  std::erase_if(text, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; });
  // ConEmu's extensions to OSC 9 start with a number.
  if (!text.empty() && std::isdigit(static_cast<unsigned char>(text.front()))) text.insert(0, " ");
  return "\x1b]9;" + text + "\x1b\\";
}

}  // namespace

std::string notification(const std::string& text, const std::function<const char*(const char*)>& env) {
  const auto value = [&env](const char* name) {
    const char* v = env(name);
    return std::string_view(v ? v : "");
  };
  const std::string_view choice = value("SERANE_NOTIFY");
  if (choice == "off") return "";
  // tmux and screen pass on a bell, but not OSC 9.
  const bool bell = choice == "bell" || !value("TMUX").empty() || !value("STY").empty() ||
                    !shows_desktop_notifications(value("TERM_PROGRAM"), value("TERM"), !value("KITTY_WINDOW_ID").empty());
  return bell ? "\a" : osc9(text);
}

std::string notification(const std::string& text) {
  return notification(text, [](const char* name) -> const char* { return std::getenv(name); });
}

}  // namespace ax
