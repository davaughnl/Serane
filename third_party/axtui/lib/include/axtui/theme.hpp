#pragma once
#include "axtui/canvas.hpp"

namespace axtui {

struct TerminalColors;

// Colours that suit a background. Most of the screen is grey, so that colour means something.
struct Theme {
  Color bg, fg, strong, muted, faint, line, panel;  // from the background up
  Color blue, amber, green, red, violet, cyan, pink, code;
  bool dark = true;
  static Theme for_background(Color bg);
  static Theme for_terminal(Color bg, const TerminalColors& colors);
};

// What widgets need to know to fit in.
struct Look {
  Theme theme;
  float ch = 8, lh = 16;  // the width of a character and the height of a line, in pixels
  // For things inside a panel, so that their own backgrounds stand out from it.
  Look raised() const;
};

}  // namespace axtui
