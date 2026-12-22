#include "choices.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <sstream>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include "term_ui.hpp"

namespace ax {

namespace {
// One byte, or false at the end of input or on Ctrl-C, which sets `interrupted`.
bool read_byte(char& c, bool* interrupted = nullptr) {
  for (;;) {
    const ssize_t n = ::read(STDIN_FILENO, &c, 1);
    if (n == 1) return true;
    if (n < 0 && errno == EINTR) {
      if (!g_cancel.exchange(false)) continue;
      if (interrupted) *interrupted = true;
    }
    return false;
  }
}

// Code points, which is columns for most text typed at a prompt.
size_t columns(const std::string& s) {
  size_t n = 0;
  for (const char c : s) n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
  return n;
}

bool ready(int ms) {
  pollfd p{STDIN_FILENO, POLLIN, 0};
  return poll(&p, 1, ms) > 0;
}
}  // namespace

std::vector<size_t> matching(const std::vector<Choice>& items, const std::string& query) {
  auto lower = [](std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
  };
  std::vector<std::string> words;
  std::istringstream in(lower(query));
  for (std::string w; in >> w;) words.push_back(w);
  std::vector<size_t> out;
  for (size_t i = 0; i < items.size(); ++i) {
    const std::string text = lower(items[i].label + " " + items[i].detail);
    if (items[i].pinned || std::all_of(words.begin(), words.end(), [&](const std::string& w) { return text.find(w) != std::string::npos; }))
      out.push_back(i);
  }
  return out;
}

Picked pick_in_terminal(Term& term, const Choices& choices) {
  if (choices.items.empty()) return {};
  termios saved{};
  if (tcgetattr(STDIN_FILENO, &saved) != 0) return {};
  termios raw = saved;
  raw.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO));
  raw.c_cc[VMIN] = 1;
  raw.c_cc[VTIME] = 0;
  if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) != 0) return {};

  const size_t count = choices.items.size();
  size_t selected = std::min(choices.selected, count - 1);
  constexpr size_t max_rows = 8;
  const size_t rows = std::min(max_rows, count);
  winsize size{};
  ioctl(STDOUT_FILENO, TIOCGWINSZ, &size);
  const size_t width = size.ws_col > 8 ? size.ws_col - 4 : 76;
  const bool typing_ok = choices.typed >= 0 && static_cast<size_t>(choices.typed) < count;
  term.out(choices.title + "\n");
  // The last line says which keys work, and is where typed text goes.
  const std::string hint = "  ↑↓ move · enter select" + std::string(count <= 9 ? " · 1-" + std::to_string(count) : "") +
                           " · esc cancel" + (typing_ok ? " · " + choices.typed_prompt : choices.search ? " · type to search: " : "");
  std::string text;
  std::vector<size_t> found = matching(choices.items, "");  // `selected` is an item, and always one of these
  auto draw_items = [&](bool again) {
    const size_t at = static_cast<size_t>(std::find(found.begin(), found.end(), selected) - found.begin());
    const size_t start = std::min(at >= rows ? at - rows + 1 : 0, found.size() > rows ? found.size() - rows : 0);
    for (size_t row = start; row < start + rows; ++row) {
      if (row >= found.size()) {  // blank, so the hint line stays where it is
        term.control("\r\x1b[2K");
        term.out("\n");
        continue;
      }
      const size_t i = found[row];
      const Choice& item = choices.items[i];
      const std::string label = std::to_string(i + 1) + ". " + item.label + (item.detail.empty() ? "" : "  " + item.detail);
      if (again) term.control("\r\x1b[2K");
      term.out(std::string(i == selected ? "› " : "  ") + clip_text(visible(label), width) + "\n");
    }
  };
  // Only the items are drawn again, above the hint line, which keeps the cursor and what is typed.
  auto draw = [&](bool again) {
    if (!again) {
      draw_items(false);
      term.out(hint);
      return;
    }
    term.control("\x1b" "7\x1b[" + std::to_string(rows) + "A");
    draw_items(true);
    term.control("\x1b" "8");
  };
  draw(false);
  Picked result;
  // The item a key chooses at once: its number or its own key.
  auto shortcut = [&](char c) -> long {
    if (choices.search && !text.empty()) return -1;
    if (c >= '1' && c <= '9' && static_cast<size_t>(c - '1') < count) return c - '1';
    for (size_t i = 0; i < count; ++i)
      if (choices.items[i].key && choices.items[i].key == c) return static_cast<long>(i);
    return -1;
  };
  for (char c = 0; read_byte(c, &result.interrupted);) {
    if (c == 3) result.interrupted = true;
    if (c == 3 || c == 4) break;
    const bool printable = static_cast<unsigned char>(c) >= 0x20 && c != 0x7f;
    if (typing_ok && (!text.empty() || (printable && shortcut(c) < 0))) {  // what to do instead
      if (c == '\r' || c == '\n') {
        result = {choices.items[static_cast<size_t>(choices.typed)].command, text};
        break;
      }
      const size_t shown = columns(visible(text));
      if (c == 0x7f || c == '\b') {
        while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80) text.pop_back();
        if (!text.empty()) text.pop_back();
      } else if (c == '\x1b') {
        text.clear();
        while (ready(10)) read_byte(c);  // the rest of an arrow key's sequence
      } else if (printable) {
        text.push_back(c);
      }
      if (shown) term.control("\x1b[" + std::to_string(shown) + "D\x1b[K");  // what is typed, again
      term.out(visible(text));
      if (selected != static_cast<size_t>(choices.typed)) selected = static_cast<size_t>(choices.typed), draw(true);
      continue;
    }
    const bool erase = c == 0x7f || c == '\b';
    if (choices.search && ((printable && shortcut(c) < 0) || (erase && !text.empty()))) {
      const size_t shown = columns(visible(text));
      if (!erase) text.push_back(c);
      else {
        while ((static_cast<unsigned char>(text.back()) & 0xC0) == 0x80) text.pop_back();
        if (!text.empty()) text.pop_back();
      }
      if (shown) term.control("\x1b[" + std::to_string(shown) + "D\x1b[K");
      term.out(visible(text));
      found = matching(choices.items, text);
      if (std::find(found.begin(), found.end(), selected) == found.end() || !text.empty()) selected = found.empty() ? count : found[0];
      draw(true);
      continue;
    }
    long pick = shortcut(c);
    if (c == '\r' || c == '\n') pick = found.empty() ? -1 : static_cast<long>(selected);
    if (pick >= 0) {
      if (typing_ok && pick == choices.typed) {  // it needs some text first
        selected = static_cast<size_t>(pick);
        draw(true);
        continue;
      }
      result.command = choices.items[static_cast<size_t>(pick)].command;
      // "y" and Enter typed together are one answer, so the Enter isn't left for whatever reads next.
      if (c != '\r' && c != '\n' && ready(250)) read_byte(c);
      break;
    }
    if (c != '\x1b') continue;
    if (!ready(40)) break;  // Esc by itself
    char seq[2];
    if (!read_byte(seq[0]) || !ready(40) || !read_byte(seq[1])) break;
    if (seq[0] != '[' && seq[0] != 'O') continue;
    if (found.empty()) continue;
    const size_t at = static_cast<size_t>(std::find(found.begin(), found.end(), selected) - found.begin()), n = found.size();
    if (seq[1] == 'A') selected = found[(at + n - 1) % n];
    else if (seq[1] == 'B') selected = found[(at + 1) % n];
    else continue;
    draw(true);
  }
  term.out("\n");
  tcsetattr(STDIN_FILENO, TCSANOW, &saved);
  term.mark_line_start();
  return result;
}

std::string choose_in_terminal(Term& term, const Choices& choices) { return pick_in_terminal(term, choices).command; }

}  // namespace ax
