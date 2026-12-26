// Controls, lists, charts and dots. Each returns a Node, so they can be combined with
// anything else. The ones that take a Ui react to input, and the rest only draw.
#pragma once
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "axtui/ui.hpp"

namespace axtui {

// ---- controls ----

// `id` is only needed when two buttons that show at once have the same label.
Node button(Ui& ui, const std::string& label, std::function<void()> on_click, bool primary = false, std::string id = "");
Node toggle(Ui& ui, const std::string& label, bool& on);
Node slider(Ui& ui, const std::string& id, float& value, float min = 0, float max = 1);
Node tabs(Ui& ui, const std::string& id, const std::vector<std::string>& labels, size_t& current);

struct InputOptions {
  std::string placeholder;
  std::function<void(const std::string&)> on_submit;  // Enter. Clear the value here if it shouldn't stay
};
// One line of text. ↑ and ↓ go through what was submitted before.
Node input(Ui& ui, const std::string& id, std::string& value, InputOptions options = {});
// Many lines of text, wrapped at words. Enter starts a new line, but not with Ctrl, so an app can
// use that to send. It fills the height it gets, so it needs a set height, as a list does.
Node text_area(Ui& ui, const std::string& id, std::string& value, const std::string& placeholder = "");

// ---- containers ----

Node panel(const Look& look, const std::string& title, Node child);
// Needs a set height, as a list does. Scrolls with the wheel, or the keyboard when focused.
Node scroll_view(Ui& ui, const std::string& id, Node child);
// Puts `child` in the middle, over everything else: layers({page, modal(ui, box)}).
Node modal(const Look& look, Node child);
// What the keys do, such as {{"q", "quit"}}.
Node key_hints(const Look& look, const std::vector<std::pair<std::string, std::string>>& keys);

// ---- lists ----

struct ListOptions {
  float row_height = 0;                  // all rows are this tall; 0 is one line
  std::function<void(size_t)> on_open;   // Enter, or a click on the selected row
};
// Only calls `row` for rows that can show, so it's as quick with a million rows as with ten.
// It fills the height it gets, so it needs a set height (the window has one).
Node list(Ui& ui, const std::string& id, size_t count, size_t& selected,
          const std::function<Node(size_t index, bool selected)>& row, ListOptions options = {});

struct Column {
  std::string title;
  float width = 0;  // in characters. 0 shares what's left
  bool right = false;
};
struct Cell {
  std::string text;
  std::optional<Color> color;
  bool bold = false;
  Cell(std::string t, std::optional<Color> c = {}, bool b = false) : text(std::move(t)), color(c), bold(b) {}
  Cell(const char* t) : text(t) {}
};
struct TableOptions {
  int sorted = -1;  // this column has an arrow
  bool descending = false;
  std::function<void(size_t column)> on_sort;  // a click on a title
  std::function<void(size_t row)> on_open;
};
Node table(Ui& ui, const std::string& id, const std::vector<Column>& columns, size_t count, size_t& selected,
           const std::function<Cell(size_t row, size_t column)>& cell, TableOptions options = {});

struct MenuItem {
  std::string label, detail, note;
};
// A short menu, without any input of its own. Each item's node has the id "item:<index>".
Node menu(const Look& look, const std::vector<MenuItem>& items, size_t& selected, size_t max_rows, float label_width,
          const std::string& empty);

// ---- charts ----
// Values that aren't finite leave a gap.

struct ChartOptions {
  std::optional<Color> color;      // blue if not set
  std::optional<float> min, max;   // from the values if not set
  float height = -1;               // below 0 fills
};
Node line_chart(const Look& look, std::vector<float> values, ChartOptions options = {});
Node bar_chart(const Look& look, std::vector<float> values, ChartOptions options = {});
// Columns of dots, with the last value on the right.
Node dot_chart(const Look& look, std::vector<float> values, int rows = 8, ChartOptions options = {});
Node ring_chart(const Look& look, float value, const std::string& label, float size, std::optional<Color> color = {});

// ---- dots ----

// A grid of dots, each with a colour. Transparent ones aren't drawn.
Node dot_matrix(int columns, int rows, const std::function<Color(int x, int y)>& color, float glow = 0.3f,
                float width = -1, float height = -1);
Node dot_meter(const Look& look, float value, int dots = 16, std::optional<Color> color = {});
Node dot_spinner(Ui& ui);

// The same number from 0 to 1 for a place every time.
float noise(int x, int y);
void draw_dot_meter(Canvas& c, Rect r, float value, int dots, Color on, Color tip, Color off);
void draw_dot_wave(Canvas& c, Rect r, int rows, float time, Color bg, Color color, Color spark);

}  // namespace axtui
