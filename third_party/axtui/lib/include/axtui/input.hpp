// Turns the bytes a terminal sends into events.
#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace axtui {

enum class Key { None, Char, Enter, Tab, Backspace, Delete, Escape, Up, Down, Left, Right, Home, End, PageUp, PageDown };

struct Event {
  enum class Type { Key, Paste, Mouse, Reply, Resize, Focus };
  enum class Mouse { Press, Release, Drag, Move, WheelUp, WheelDown, WheelOther };
  Type type = Type::Key;
  Key key = Key::None;
  std::string text;  // the character typed, the pasted text, or the terminal's reply
  bool ctrl = false, alt = false, shift = false;
  bool release = false;  // only with held keys (see LoopOptions)
  bool focused = true;   // for Focus
  char32_t code = 0;     // the key itself, so 'w' even with Shift
  Mouse mouse = Mouse::Move;
  int button = 0;  // 0 left, 1 middle, 2 right
  float x = 0, y = 0;  // as the terminal sent them, from 1

  bool is(char c) const { return type == Type::Key && !release && key == Key::Char && text.size() == 1 && text[0] == c; }
  bool is_ctrl(char c) const { return ctrl && !alt && is(c); }
};

class InputParser {
 public:
  void feed(std::string_view bytes, std::vector<Event>& out);
  // An Escape key and the start of a sequence look the same until more bytes arrive.
  // When none do, call this to treat them as the key.
  bool waiting() const { return !buf_.empty() && !pasting_; }
  void flush(std::vector<Event>& out);

 private:
  size_t parse(std::string_view s, std::vector<Event>& out);  // bytes used; 0 to wait for more
  std::string buf_, paste_;
  bool pasting_ = false;
};

}  // namespace axtui
