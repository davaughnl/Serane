#include "pixel_terminal.hpp"

#include "util.hpp"

namespace ax {

PixelTerminal pixel_terminal() {
  const std::string ui = env_value("SERANE_UI");
  if (ui == "plain") return {false, "SERANE_UI=plain: text interface"};
  if (ui == "pixel") return {true, "SERANE_UI=pixel: pixel interface will be tried"};
  if (!env_value("TMUX").empty() || !env_value("STY").empty())
    return {false, "inside tmux/screen: text interface"};
  const std::string program = env_value("TERM_PROGRAM"), term = env_value("TERM");
  std::string name;
  if (program == "rex" || program == "gx") name = "Rex";
  else if (program == "ghostty" || term == "xterm-ghostty") name = "Ghostty";
  else if (program == "WezTerm") name = "WezTerm";
  else if (!env_value("KITTY_WINDOW_ID").empty() || term == "xterm-kitty") name = "kitty";
  if (!name.empty()) return {true, name + ": pixel interface available"};
  return {false, "this terminal: text interface (pixel needs Rex, Ghostty, kitty or WezTerm, or SERANE_UI=pixel)"};
}

}  // namespace ax
