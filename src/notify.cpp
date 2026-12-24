#include "notify.hpp"

#include <cstdlib>
#include <string_view>

namespace ax {

std::string notification(const std::string& text, const std::function<const char*(const char*)>& env) {
  auto value = [&](const char* name) {
    const char* v = env(name);
    return std::string(v ? v : "");
  };
  const std::string choice = value("PIKACHU_NOTIFY");
  if (choice == "off") return "";
  const std::string program = value("TERM_PROGRAM"), term = value("TERM");
  // tmux and screen pass on a bell, but not OSC 9.
  const bool inside = !value("TMUX").empty() || !value("STY").empty();
  const bool desktop = program == "iTerm.app" || program == "ghostty" || program == "WezTerm" ||
                       term == "xterm-kitty" || term == "xterm-ghostty" || !value("KITTY_WINDOW_ID").empty();
  if (choice == "bell" || inside || !desktop) return "\a";
  std::string plain;  // no control characters: they could end the sequence and start another
  for (const char c : text)
    if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7f) plain += c;
  // ConEmu's extensions to OSC 9 start with a number and a semicolon.
  if (!plain.empty() && plain[0] >= '0' && plain[0] <= '9') plain.insert(0, " ");
  return "\x1b]9;" + plain + "\x1b\\";
}

std::string notification(const std::string& text) {
  return notification(text, [](const char* name) -> const char* { return std::getenv(name); });
}

}  // namespace ax
