// SERANE's still-horizon look: deep indigo ink, lots of negative space, a thin aurora gradient
// (teal, cyan, violet, coral), dotted orbits and pearl. The splash, the working indicator and the
// meter are drawn from here, so the look can change in one place.
#pragma once
#include "axtui/canvas.hpp"
#include "axtui/theme.hpp"

namespace ax::ui::blocks {

// Ink is the darkest block: it reads as a gap between colours on a dark background.
struct Palette {
  axtui::Color ink, teal, coral, violet, cyan, pearl, green;
};
Palette palette(const axtui::Theme& t);

// Gives the theme's accents the palette's colours, adjusted so text in them stays readable.
void tint(axtui::Theme& t);

// The brand colour: what marks the prompt, the user's messages and the wordmark.
axtui::Color brand(const axtui::Theme& t);

// One square block with its corner on a whole pixel, and a hairline gap to its neighbours when there's room.
void block(axtui::Canvas& c, float x, float y, float size, axtui::Color color);

// The empty screen, SERANE's still horizon: the wordmark rises in over a thin aurora line, ringed by
// dotted orbits and sparse stars, with lots of negative space. `age` is seconds since it first showed.
// Returns whether it's still settling.
bool splash(axtui::Canvas& c, axtui::Rect r, const axtui::Theme& t, float age, float mouse_x, float mouse_y);

// Working: five orbit dots rising and falling in turn over a faint horizon line.
void wave(axtui::Canvas& c, axtui::Rect r, float time, const axtui::Theme& t);

// How full something is from 0 to 1, as a thin aurora gradient line.
void meter(axtui::Canvas& c, axtui::Rect r, float value, int count, const axtui::Theme& t, axtui::Color on);

}  // namespace ax::ui::blocks
