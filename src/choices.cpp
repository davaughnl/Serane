#include "choices.hpp"

#include <algorithm>
#include <cerrno>
#include <poll.h>
#include <sstream>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include "term_ui.hpp"
#include "util.hpp"

namespace ax {

namespace {

// One byte; false at the end of input or on Ctrl-C, which sets `interrupted`.
bool read_byte(char& c, bool* interrupted = nullptr) {
  for (;;) {
    const ssize_t n = ::read(STDIN_FILENO, &c, 1);
    if (n == 1) return true;
    if (n >= 0 || errno != EINTR) return false;
    if (!g_cancel.exchange(false)) continue;
    if (interrupted) *interrupted = true;
    return false;
  }
}

bool ready(int ms) {
  pollfd p{STDIN_FILENO, POLLIN, 0};
  return poll(&p, 1, ms) > 0;
}

bool continuation(char c) { return (static_cast<unsigned char>(c) & 0xC0) == 0x80; }

void erase_last(std::string& s) {
  while (!s.empty() && continuation(s.back())) s.pop_back();
  if (!s.empty()) s.pop_back();
}

// The list on screen: up to 8 rows of items, then a hint line under them, which keeps the cursor and what is typed.
class Picker {
 public:
  Picker(Term& term, const Choices& choices)
      : term_(term),
        choices_(choices),
        count_(choices.items.size()),
        rows_(std::min<size_t>(8, count_)),
        selected_(std::min(choices.selected, count_ - 1)),
        typing_(choices.typed >= 0 && static_cast<size_t>(choices.typed) < count_),
        found_(matching(choices.items, "")) {
    winsize size{};
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &size);
    columns_ = size.ws_col > 8 ? size.ws_col : 80;
    width_ = columns_ - 4;
  }

  Picked run() {
    term_.out(choices_.title + "\n");
    draw();
    for (char c = 0; read_byte(c, &result_.interrupted);) {
      if (c == 3) result_.interrupted = true;
      if (c == 3 || c == 4 || !key(c)) break;
    }
    // The list and hint make way for what was chosen, so no other row is left looking selected.
    erase(drawn_);
    if (chosen_ >= 0) {
      const std::string said = result_.text.empty() ? "" : ": " + result_.text;
      term_.out("› " + clip_text(visible(choices_.items[static_cast<size_t>(chosen_)].label + said), width_) + "\n");
    }
    return result_;
  }

 private:
  // False once the question is answered or dropped.
  bool key(char c) {
    const bool enter = c == '\r' || c == '\n';
    const bool erase = c == 0x7f || c == '\b';
    const bool printable = static_cast<unsigned char>(c) >= 0x20 && c != 0x7f;
    // Where an answer can be typed, a letter chooses nothing before Enter: "add a test first" must not mean "a".
    // A number still chooses at once, except where the item says not: "2 more tests" must not save a rule.
    const long numbered = c >= '1' && c <= '9' ? shortcut(c) : -1;
    const bool number = numbered >= 0 && !choices_.items[static_cast<size_t>(numbered)].needs_enter;
    if (typing_ && (!text_.empty() || (printable && !number))) return type(c, enter, erase, printable);
    if (choices_.search && ((printable && shortcut(c) < 0) || (erase && !text_.empty()))) {
      erase ? erase_last(text_) : void(text_.push_back(c));
      found_ = matching(choices_.items, text_);
      if (!text_.empty() || position() == found_.size()) selected_ = found_.empty() ? count_ : found_[0];
      redraw();
      return true;
    }
    long pick = shortcut(c);
    if (enter) pick = found_.empty() ? -1 : static_cast<long>(selected_);
    if (pick >= 0) {
      if (typing_ && pick == choices_.typed) return select(static_cast<size_t>(pick)), true;  // needs some text first
      result_.command = choices_.items[static_cast<size_t>(chosen_ = pick)].command;
      // "y" and Enter typed together are one answer, so the Enter isn't left for whatever reads next.
      if (!enter && ready(250)) read_byte(c);
      return false;
    }
    return c != '\x1b' || arrow();
  }

  // What to do instead of the items, as a line of text for one of them.
  bool type(char c, bool enter, bool erase, bool printable) {
    if (enter) {
      const long item = answered();
      chosen_ = item >= 0 ? item : choices_.typed;
      result_.command = choices_.items[static_cast<size_t>(chosen_)].command;
      if (item < 0) result_.text = text_;
      return false;
    }
    retype([&] {
      if (erase) erase_last(text_);
      else if (c == '\x1b') {
        text_.clear();
        while (ready(10)) read_byte(c);  // the rest of an arrow key's sequence
      } else if (printable) text_.push_back(c);
    });
    const long item = answered();
    const auto meant = static_cast<size_t>(item >= 0 ? item : choices_.typed);
    if (selected_ != meant) select(meant);
    return true;
  }

  // The item that what is typed names by itself, as its key or number, or as yes or no; else -1.
  long answered() const {
    const std::string word = lowered(text_);
    const char c = word == "yes" ? 'y' : word == "no" ? 'n' : word.size() == 1 ? word[0] : 0;
    const long item = c ? shortcut(c) : -1;
    return item == choices_.typed ? -1 : item;
  }

  // After an Esc: false if it was pressed by itself.
  bool arrow() {
    if (!ready(40)) return false;
    char first = 0, second = 0;
    if (!read_byte(first) || !ready(40) || !read_byte(second)) return false;
    const size_t n = found_.size();
    if ((first == '[' || first == 'O') && n && (second == 'A' || second == 'B'))
      select(found_[(position() + (second == 'A' ? n - 1 : 1)) % n]);
    return true;
  }

  // The item a key chooses at once, by number or its own key, or -1.
  long shortcut(char c) const {
    if (choices_.search && !text_.empty()) return -1;
    if (c >= '1' && c <= '9' && static_cast<size_t>(c - '1') < count_) return c - '1';
    for (size_t i = 0; i < count_; ++i)
      if (choices_.items[i].key && choices_.items[i].key == c) return static_cast<long>(i);
    return -1;
  }

  size_t position() const { return static_cast<size_t>(std::find(found_.begin(), found_.end(), selected_) - found_.begin()); }

  // Changes the typed text and shows it again. Columns are counted in code points.
  template <class Change>
  void retype(Change change) {
    const std::string before = visible(text_);
    const auto columns = std::count_if(before.begin(), before.end(), [](char c) { return !continuation(c); });
    change();
    if (columns) term_.control("\x1b[" + std::to_string(columns) + "D\x1b[K");
    term_.out(visible(text_));
    hint_.replace(hint_.size() - before.size(), before.size(), visible(text_));
  }

  // Moves the mark by rewriting the rows alone, leaving the hint and the cursor where they are.
  void select(size_t item) {
    selected_ = item;
    const std::vector<std::string> now = lines();
    if (now.size() != drawn_) return redraw();
    term_.control("\x1b" "7\r\x1b[" + std::to_string(drawn_ + wrapped()) + "A");
    for (const std::string& line : now) term_.control("\x1b[2K"), term_.out(line + "\n");
    term_.control("\x1b" "8");
  }

  // How many lines a narrow window adds to the hint.
  size_t wrapped() const {
    const auto width = std::count_if(hint_.begin(), hint_.end(), [](char c) { return !continuation(c); });
    return width ? static_cast<size_t>(width - 1) / columns_ : 0;
  }

  // Takes the hint off the screen, and `above` rows of items before it.
  void erase(size_t above) {
    const size_t up = above + wrapped();
    term_.control("\r" + (up ? "\x1b[" + std::to_string(up) + "A" : "") + "\x1b[J");
  }

  void redraw() {
    erase(drawn_);
    draw();
  }

  // The rows of items as they should look now.
  std::vector<std::string> lines() const {
    const size_t at = position(), n = found_.size();
    const size_t start = std::min(at >= rows_ ? at - rows_ + 1 : 0, n > rows_ ? n - rows_ : 0);
    std::vector<std::string> out;
    for (size_t row = start; row < std::min(start + rows_, n); ++row) {
      const size_t i = found_[row];
      const Choice& item = choices_.items[i];
      std::string label = std::to_string(i + 1) + ". " + item.label;
      // What a choice covers must not be cut off, so a narrow window gives it a line of its own.
      const bool below = !item.detail.empty() && label.size() + 2 + item.detail.size() > width_;
      if (!item.detail.empty() && !below) label += "  " + item.detail;
      out.push_back((i == selected_ ? "› " : "  ") + clip_text(visible(label), width_));
      if (below) out.push_back("     " + clip_text(visible(item.detail), width_ - 3));
    }
    if (!n) out.push_back("  no match");
    return out;
  }

  void draw() {
    const std::vector<std::string> now = lines();
    for (const std::string& line : now) term_.out(line + "\n");
    drawn_ = now.size();
    const size_t n = found_.size();
    hint_ = "  ↑↓ move · enter select" + (count_ <= 9 ? " · 1-" + std::to_string(count_) : "") + " · esc cancel" +
            (n > rows_ ? " · " + std::to_string(n - rows_) + " more" : "") +
            (typing_ ? " · " + choices_.typed_prompt : choices_.search ? " · type to search: " : "") + visible(text_);
    if (hint_.size() > columns_ + 8)  // the arrows and dots are a few bytes wider than they look
      hint_ = "  ↑↓ · enter · esc" + (typing_ ? " · " + choices_.typed_prompt : choices_.search ? " · type to search: " : "") + visible(text_);
    term_.out(hint_);
  }

  Term& term_;
  const Choices& choices_;
  const size_t count_, rows_;
  size_t selected_;  // an item, always one of found_ unless none is
  const bool typing_;
  std::vector<size_t> found_;
  size_t width_ = 76;
  std::string text_, hint_;
  size_t columns_ = 80, drawn_ = 0;
  long chosen_ = -1;
  Picked result_;
};

}  // namespace

std::vector<size_t> matching(const std::vector<Choice>& items, const std::string& query) {
  std::vector<std::string> words;
  std::istringstream in(lowered(query));
  for (std::string w; in >> w;) words.push_back(w);
  std::vector<size_t> out;
  for (size_t i = 0; i < items.size(); ++i) {
    const std::string text = lowered(items[i].label + " " + items[i].detail);
    const auto found = [&](const std::string& w) { return text.find(w) != std::string::npos; };
    if (items[i].pinned || std::all_of(words.begin(), words.end(), found)) out.push_back(i);
  }
  return out;
}

Picked pick_in_terminal(Term& term, const Choices& choices) {
  termios saved{};
  if (choices.items.empty() || tcgetattr(STDIN_FILENO, &saved) != 0) return {};
  termios raw = saved;
  raw.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO));
  raw.c_cc[VMIN] = 1;
  raw.c_cc[VTIME] = 0;
  if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) return {};
  const Picked result = Picker(term, choices).run();
  tcsetattr(STDIN_FILENO, TCSANOW, &saved);
  term.mark_line_start();
  return result;
}

std::string choose_in_terminal(Term& term, const Choices& choices) { return pick_in_terminal(term, choices).command; }

}  // namespace ax
