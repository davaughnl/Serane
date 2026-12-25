// The Serane wordmark, as a grid of square blocks: lowercase serane and a teal cursor
// bar exactly as tall as the letterforms.
#pragma once
#include "axtui/canvas.hpp"

namespace ax::ui::logo {

constexpr int kCols = 32, kRows = 7;
constexpr float kAspect = static_cast<float>(kCols) / kRows;  // width over height

// Whether the block at column `x` and row `y` is part of the mark. False outside it.
bool ink(int x, int y);

// Whether the block is part of the cursor bar (drawn teal, the rest in the face colour).
bool bar(int x, int y);

// Which letter column `x` belongs to, counting from 0, or -1 between letters.
// The cursor bar counts as the last letter, so it animates in after the wordmark.
int letter(int x);
constexpr int kLetters = 7;

// Draws it solid, about `height` pixels tall, with every block the same whole number of pixels.
void draw(axtui::Canvas& c, float x, float y, float height, axtui::Color face, axtui::Color bar_color);

}  // namespace ax::ui::logo
