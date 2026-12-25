#include "ui/logo.hpp"

#include <algorithm>
#include <cmath>

namespace ax::ui::logo {

namespace {
// serane + cursor bar, one block between letters. B is the bar.
const char* const kMark[kRows] = {
    ".##...##..#.##..##..#.##..##..BB",
    "#..#.#..#.##.#.#..#.##.#.#..#.BB",
    "#....####.#......#.#.##.####.BB",
    ".##..#....#....####.#..#.#....BB",
    "...#.#....#....#..#.#..#.#....BB",
    "#..#.#..#.#....#..#.#..#.#..#.BB",
    ".##...##..#.....###.#..#..##..BB",
};
}  // namespace

bool ink(int x, int y) {
  return x >= 0 && y >= 0 && x < kCols && y < kRows && kMark[y][x] != '.';
}

bool bar(int x, int y) {
  return x >= 0 && y >= 0 && x < kCols && y < kRows && kMark[y][x] == 'B';
}

int letter(int x) {
  if (x < 0 || x >= kCols) return -1;
  int n = 0;
  bool in = false;
  for (int col = 0; col <= x; ++col) {
    bool any = false;
    for (int row = 0; row < kRows; ++row) any = any || ink(col, row);
    if (any && !in) ++n;
    in = any;
  }
  return in ? n - 1 : -1;
}

void draw(axtui::Canvas& c, float x, float y, float height, axtui::Color face, axtui::Color bar_color) {
  const float cell = std::max(1.f, std::round(height / kRows));
  const float gap = cell >= 5 ? 1 : 0;
  const float x0 = std::round(x), y0 = std::round(y + (height - cell * kRows) / 2);
  for (int row = 0; row < kRows; ++row)
    for (int col = 0; col < kCols; ++col)
      if (ink(col, row))
        c.rect({x0 + col * cell, y0 + row * cell, cell - gap, cell - gap}, bar(col, row) ? bar_color : face);
}

}  // namespace ax::ui::logo
