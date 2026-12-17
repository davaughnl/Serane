// pikachu's block look, after flat-colour pixel posters: thick bars and square blocks in yellow, red and
// blue, with pink and cream for accent. The splash, the working indicator and the meter are drawn from
// here, so the look can change in one place.
#pragma once
#include "axtui/canvas.hpp"
#include "axtui/theme.hpp"

namespace ax::ui::blocks {

// Ink is the darkest block: it reads as a gap between colours on a dark background.
struct Palette {
  axtui::Color ink, yellow, red, blue, pink, cream, green;
};
Palette palette(const axtui::Theme& t);

// Gives the theme's accents the palette's colours, adjusted so text in them stays readable.
void tint(axtui::Theme& t);

// The brand colour: what marks the prompt, the user's messages and the wordmark.
axtui::Color brand(const axtui::Theme& t);

// One square block with its corner on a whole pixel, and a hairline gap to its neighbours when there's room.
void block(axtui::Canvas& c, float x, float y, float size, axtui::Color color);

// The empty screen: bars of flat colour grow down from the top, longer at the sides, and the wordmark
// drops in under them letter by letter. `age` is seconds since it first showed; bars reach towards the
// mouse. Once landed it keeps drifting: bars breathe, colours swap, blocks drip. Returns whether it's still landing.
bool splash(axtui::Canvas& c, axtui::Rect r, const axtui::Theme& t, float age, float mouse_x, float mouse_y);

// Working: a short row of coloured bars that rise and fall like a level meter.
void wave(axtui::Canvas& c, axtui::Rect r, float time, const axtui::Theme& t);

// How full something is from 0 to 1, as a row of `count` blocks.
void meter(axtui::Canvas& c, axtui::Rect r, float value, int count, const axtui::Theme& t, axtui::Color on);

}  // namespace ax::ui::blocks
