#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace ax {

struct Choice {
  std::string label, detail, command;
  char key = 0;  // a key that chooses it at once, or 0
};

struct Choices {
  std::string title;
  std::vector<Choice> items;
  size_t selected = 0;
  std::string subtitle;  // a line under the title, or ""
  long current = -1;     // the item in use now, ticked; -1 if none
  // The item that typing chooses: any key that isn't a shortcut starts a line of text for it,
  // asked for with `typed_prompt`. -1 if typing does nothing.
  long typed = -1;
  std::string typed_prompt;
};

struct Picked {
  std::string command;  // "" on cancellation
  std::string text;     // what was typed, for Choices::typed
  bool interrupted = false;  // cancelled with Ctrl-C
};

class Term;
// Arrow keys move, enter chooses, 1-9 and each item's key choose at once, esc cancels.
Picked pick_in_terminal(Term& term, const Choices& choices);
// Returns the selected command, or an empty string on cancellation.
std::string choose_in_terminal(Term& term, const Choices& choices);

}  // namespace ax
