#include "pixel_terminal.hpp"

#include <cstdlib>
#include <string>

namespace ax {
namespace {
std::string env(const char* name) {
  const char* v = std::getenv(name);
  return v ? v : "";
}
}  // namespace

PixelTerminal pixel_terminal() {
  const std::string ui = env("SERANE_UI");
  if (ui == "plain") return {false, "SERANE_UI=plain: text interface"};
  if (ui == "pixel") return {true, "SERANE_UI=pixel: pixel interface will be tried"};
  if (!env("TMUX").empty() || !env("STY").empty())
    return {false, "inside tmux/screen: text interface"};
  const std::string program = env("TERM_PROGRAM"), term = env("TERM");
  std::string name;
  if (program == "rex" || program == "gx") name = "Rex";
  else if (program == "ghostty" || term == "xterm-ghostty") name = "Ghostty";
  else if (program == "WezTerm") name = "WezTerm";
  else if (!env("KITTY_WINDOW_ID").empty() || term == "xterm-kitty") name = "kitty";
  if (!name.empty()) return {true, name + ": pixel interface available"};
  return {false, "this terminal: text interface (pixel needs Rex, Ghostty, kitty or WezTerm, or SERANE_UI=pixel)"};
}

}  // namespace ax
