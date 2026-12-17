// The PIKACHU wordmark, as a grid of square blocks.
#pragma once
#include "axtui/canvas.hpp"

namespace ax::ui::logo {

constexpr int kCols = 41, kRows = 7;
constexpr float kAspect = static_cast<float>(kCols) / kRows;  // width over height

// Whether the block at column `x` and row `y` is part of the mark. False outside it.
bool ink(int x, int y);

// Which letter column `x` belongs to, counting from 0, or -1 between letters.
int letter(int x);
constexpr int kLetters = 7;

// Draws it solid, about `height` pixels tall, with every block the same whole number of pixels.
void draw(axtui::Canvas& c, float x, float y, float height, axtui::Color color);

}  // namespace ax::ui::logo
