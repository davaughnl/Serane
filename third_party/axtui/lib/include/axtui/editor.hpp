// A multi-line text field with history.
#pragma once
#include <string>
#include <vector>

#include "axtui/input.hpp"

namespace axtui {

class Editor {
 public:
  const std::string& text() const { return text_; }
  size_t cursor() const { return cursor_; }
  bool empty() const { return text_.empty(); }
  void set(std::string s, size_t from_end = 0);  // and where the cursor goes
  std::string take();  // returns the text, adds it to the history and clears the field
  // Returns false for keys it has no use for, including Enter on its own.
  bool handle(const Event& e);
  bool history(int step);  // -1 is older
  void remember(const std::string& s);

  struct Place { int line, col; };
  // Splits the text into lines of at most `cols` columns, and finds the cursor in them.
  std::vector<std::string> lines(int cols, Place* cursor) const;

 private:
  void insert(const std::string& s);
  size_t left(size_t from) const;
  size_t right(size_t from) const;
  size_t word_left(size_t from) const;
  size_t word_right(size_t from) const;
  size_t line_start() const;
  size_t line_end() const;
  bool vertical(int step);

  std::string text_, draft_;
  size_t cursor_ = 0;
  std::vector<std::string> history_;
  size_t at_ = 0;  // history_.size() is the draft
};

}  // namespace axtui
