// Whether this terminal can show the pixel interface, shared by the interface and `serane doctor`
// so the two can't drift. The text interface is fully supported either way.
#pragma once

#include <string>

namespace ax {

struct PixelTerminal {
  bool eligible = false;
  std::string detail;  // what was found, in words
};

PixelTerminal pixel_terminal();

}  // namespace ax
