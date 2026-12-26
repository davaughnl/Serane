#include "axtui/editor.hpp"

#include <algorithm>

#include "axtui/text.hpp"

namespace axtui {

void Editor::set(std::string s, size_t from_end) {
  text_ = std::move(s);
  cursor_ = text_.size() - std::min(from_end, text_.size());
}

void Editor::remember(const std::string& s) {
  if (!s.empty() && (history_.empty() || history_.back() != s)) history_.push_back(s);
  at_ = history_.size();
  draft_.clear();
}

std::string Editor::take() {
  std::string s;
  s.swap(text_);
  cursor_ = 0;
  remember(s);
  return s;
}

void Editor::insert(const std::string& s) {
  text_.insert(cursor_, s);
  cursor_ += s.size();
}

size_t Editor::right(size_t from) const {
  if (from >= text_.size()) return text_.size();
  next_cluster(text_, from);
  return from;
}

size_t Editor::left(size_t from) const {
  // Start at the previous newline, which always begins a cluster.
  size_t i = from ? text_.rfind('\n', from - 1) : 0;
  i = i == std::string::npos ? 0 : i;
  size_t last = i;
  while (i < from) {
    last = i;
    next_cluster(text_, i);
  }
  return from ? last : 0;
}

static bool space_at(const std::string& s, size_t i) { return s[i] == ' ' || s[i] == '\n'; }

size_t Editor::word_left(size_t i) const {
  while (i && space_at(text_, i - 1)) --i;
  while (i && !space_at(text_, i - 1)) --i;
  return i;
}

size_t Editor::word_right(size_t i) const {
  while (i < text_.size() && space_at(text_, i)) ++i;
  while (i < text_.size() && !space_at(text_, i)) ++i;
  return i;
}

size_t Editor::line_start() const {
  if (!cursor_) return 0;
  size_t nl = text_.rfind('\n', cursor_ - 1);
  return nl == std::string::npos ? 0 : nl + 1;
}

size_t Editor::line_end() const {
  size_t nl = text_.find('\n', cursor_);
  return nl == std::string::npos ? text_.size() : nl;
}

bool Editor::vertical(int step) {
  const size_t start = line_start();
  int col = text_cols(std::string_view(text_).substr(start, cursor_ - start));
  size_t to;
  if (step < 0) {
    if (start == 0) return false;
    size_t nl = start >= 2 ? text_.rfind('\n', start - 2) : std::string::npos;
    to = nl == std::string::npos ? 0 : nl + 1;
  } else {
    to = line_end();
    if (to == text_.size()) return false;
    ++to;
  }
  while (to < text_.size() && text_[to] != '\n' && col > 0) {
    size_t next = to;
    col -= next_cluster(text_, next).cols;
    if (col < 0) break;
    to = next;
  }
  cursor_ = to;
  return true;
}

bool Editor::history(int step) {
  const size_t to = at_ + static_cast<size_t>(step);  // wraps past the ends
  if (to > history_.size()) return false;
  if (at_ == history_.size()) draft_ = text_;
  at_ = to;
  set(at_ == history_.size() ? draft_ : history_[at_]);
  return true;
}

bool Editor::handle(const Event& e) {
  if (e.type == Event::Type::Paste) {
    std::string s;
    for (size_t i = 0; i < e.text.size(); ++i) {  // terminals send pasted newlines as \r
      if (e.text[i] != '\r') s += e.text[i];
      else if (i + 1 >= e.text.size() || e.text[i + 1] != '\n') s += '\n';
    }
    insert(visible(s));
    return true;
  }
  if (e.type != Event::Type::Key || e.release) return false;
  auto erase = [&](size_t a, size_t b) {
    text_.erase(a, b - a);
    cursor_ = a;
  };
  switch (e.key) {
    case Key::Enter:
      if (!e.shift && !e.alt) return false;
      insert("\n");
      return true;
    case Key::Backspace: erase(e.alt || e.ctrl ? word_left(cursor_) : left(cursor_), cursor_); return true;
    case Key::Delete: erase(cursor_, right(cursor_)); return true;
    case Key::Left: cursor_ = e.alt || e.ctrl ? word_left(cursor_) : left(cursor_); return true;
    case Key::Right: cursor_ = e.alt || e.ctrl ? word_right(cursor_) : right(cursor_); return true;
    case Key::Home: cursor_ = line_start(); return true;
    case Key::End: cursor_ = line_end(); return true;
    case Key::Up: return vertical(-1) || history(-1);
    case Key::Down: return vertical(1) || history(1);
    case Key::Char: break;
    default: return false;
  }
  if (e.ctrl && !e.alt) {
    if (e.is('a')) cursor_ = line_start();
    else if (e.is('e')) cursor_ = line_end();
    else if (e.is('u')) erase(line_start(), cursor_);
    else if (e.is('k')) erase(cursor_, line_end());
    else if (e.is('w')) erase(word_left(cursor_), cursor_);
    else return false;
    return true;
  }
  if (e.alt && !e.ctrl) {
    if (e.is('b')) return cursor_ = word_left(cursor_), true;
    if (e.is('f')) return cursor_ = word_right(cursor_), true;
    return false;
  }
  if (e.ctrl) return false;
  insert(visible(e.text));
  return true;
}

std::vector<std::string> Editor::lines(int cols, Place* cursor) const {
  cols = std::max(2, cols);
  std::vector<std::string> out(1);
  int used = 0;
  Place at{0, 0};
  for (size_t i = 0; i < text_.size();) {
    if (i == cursor_) at = {static_cast<int>(out.size()) - 1, used};
    Cluster c = next_cluster(text_, i);
    if (c.bytes == "\n") {
      out.emplace_back();
      used = 0;
      continue;
    }
    if (used + c.cols > cols) {
      if (i - c.bytes.size() == cursor_) at = {static_cast<int>(out.size()), 0};
      out.emplace_back();
      used = 0;
    }
    out.back() += c.bytes;
    used += c.cols;
  }
  if (cursor_ >= text_.size()) {
    if (used >= cols) {
      out.emplace_back();
      used = 0;
    }
    at = {static_cast<int>(out.size()) - 1, used};
  }
  if (cursor) *cursor = at;
  return out;
}

}  // namespace axtui
