// Paragraphs set like print: proportional text broken into lines of any widths.
//
// It follows pretext (github.com/chenglou/pretext): prepare() measures every word once, and
// break_lines() is then only arithmetic over those widths, so text can be laid out again on
// every frame, around things that move. Lines can be broken greedily, as browsers do, or with
// Knuth and Plass's method, which looks at the whole paragraph and keeps spacing even.
//
//   Prepared p = prepare({{"Some ", &serif, ink}, {"emphasis", &italic, ink}, {" here.", &serif, ink}});
//   auto lines = break_lines(p, [&](int line) { return line < 3 ? 300.f : 400.f; });
//   for (const LaidLine& l : lines) place(p, l, Justify::Optimal, [&](float x, const Item& it) { ... });
#pragma once
#include <functional>
#include <string>
#include <vector>

#include "axtui/canvas.hpp"
#include "axtui/face.hpp"

namespace axtui {

// A piece of text in one style. Words can run on from one piece into the next.
struct Run {
  std::string text;
  Face* face = nullptr;
  Color color;
};

// Knuth and Plass's boxes (words), glue (spaces) and penalties (places to break inside words).
struct Item {
  enum class Type { Box, Glue, Penalty };
  Type type = Type::Box;
  float width = 0, stretch = 0, shrink = 0;
  float penalty = 0;  // for Penalty: the cost of breaking here. kForced or below must break
  bool flagged = false;  // a break after a hyphen; two in a row cost more
  std::string text;      // for Box
  Face* face = nullptr;
  Color color;
};
constexpr float kForced = -10000;

struct Prepared {
  std::vector<Item> items;
  float natural = 0;  // its width on one line
};

// Measures the words. Breaks are allowed at spaces, and after hyphens and dashes. `indent`
// starts the first line further in.
Prepared prepare(const std::vector<Run>& runs, float indent = 0);

enum class Justify {
  Optimal,  // Knuth and Plass, both edges straight
  Greedy,   // as full as each line can be, then stretched to both edges, as browsers do
  Ragged,   // as full as each line can be, with a ragged right edge
};

struct LaidLine {
  size_t from = 0, to = 0;  // the items on it: [from, to)
  float width = 0;          // the room it had
  float natural = 0;        // what it needs with plain spaces
  float ratio = 0;          // how much its spaces stretch (above 0) or shrink (below)
  bool last = false;        // the paragraph's last line, which isn't stretched
};

// The width of each line, from 0. It may be called with the same line more than once.
using Widths = std::function<float(int line)>;

std::vector<LaidLine> break_lines(const Prepared& p, const Widths& width, Justify how = Justify::Optimal);

// Calls `f` with each word on the line and where it starts.
void place(const Prepared& p, const LaidLine& line, Justify how, const std::function<void(float x, const Item& word)>& f);

// The narrowest width, up to `max_width`, that keeps the same number of lines: headlines whose
// lines are about the same length, like CSS's text-wrap: balance.
float balanced_width(const Prepared& p, float max_width);

// How uneven the spacing is: the average of |ratio| over lines that aren't last. Lower is better.
float looseness(const std::vector<LaidLine>& lines);

}  // namespace axtui
