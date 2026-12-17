// The pixel interface for an interactive session, in terminals with the kitty graphics protocol.
#pragma once
#include <functional>

namespace ax {
class Repl;
}

namespace ax::ui {

// Runs the session until the user quits, then says how to continue it. `start` runs first, and what it
// prints is shown in the interface. Returns false, having changed nothing, if this terminal can't show it.
// It's only tried in terminals known to show images (Rex, Ghostty, kitty, WezTerm), or anywhere with PIKACHU_UI=pixel.
bool run_pixel(Repl& repl, const std::function<void()>& start);

}  // namespace ax::ui
