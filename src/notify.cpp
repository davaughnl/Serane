#include "notify.hpp"

#include <cstdlib>

namespace ax {

std::string notification(const std::string& text, const std::function<const char*(const char*)>& env) {
  const auto value = [&](const char* name) -> std::string {
    const char* v = env(name);
    return v ? v : "";
  };
  const std::string choice = value("SERANE_NOTIFY"), program = value("TERM_PROGRAM"), term = value("TERM");
  if (choice == "off") return "";
  // tmux and screen pass on a bell, but not OSC 9.
  const bool multiplexed = !value("TMUX").empty() || !value("STY").empty();
  const bool desktop = program == "iTerm.app" || program == "ghostty" || program == "WezTerm" || term == "xterm-kitty" ||
                       term == "xterm-ghostty" || !value("KITTY_WINDOW_ID").empty();
  if (choice == "bell" || multiplexed || !desktop) return "\a";
  std::string plain;  // control characters could end the sequence and start another
  for (const char c : text)
    if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7f) plain += c;
  // ConEmu's extensions to OSC 9 start with a number.
  if (!plain.empty() && plain[0] >= '0' && plain[0] <= '9') plain.insert(0, " ");
  return "\x1b]9;" + plain + "\x1b\\";
}

std::string notification(const std::string& text) {
  return notification(text, [](const char* name) -> const char* { return std::getenv(name); });
}

}  // namespace ax
