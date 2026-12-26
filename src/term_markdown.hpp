// Renders streaming markdown for a terminal: headings, bold, code, lists, links, quotes and tables. Text is
// printed as soon as its look is certain, so only possible table lines and links wait for their end.
#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace ax {

class TermMarkdown {
 public:
  // Gets the text to print, and its style: ansi:: codes together, or "" for plain text.
  using Print = std::function<void(const std::string& style, std::string_view text)>;
  // `width`: the terminal's columns, for tables. 0 if there's no limit.
  explicit TermMarkdown(Print print, int width = 0) : print_(std::move(print)), width_(width) {}

  void feed(std::string_view text);
  void finish();  // the reply has ended: shows what was held back
  void set_width(int width) { width_ = width; }

 private:
  enum class Line { Unknown, Text, Fence, Table };
  // What the text being printed is inside of. All of it ends with the line.
  struct Inside {
    bool heading = false, quote = false, bold = false, italic = false, code = false;
  };

  // Taking a reply apart into lines.
  void character(char c);
  void classify();  // decides what kind of line line_ starts, once it can
  void classify_in_fence();
  void classify_heading(const std::string& start);
  void classify_quote(const std::string& indent, const std::string& start);
  void classify_bullet(const std::string& indent, const std::string& start);
  void begin_text(std::string rest);  // the line is running text, `rest` of it still to print

  // Running text. Each takes the position of a marker in held_ and returns where to carry on, or nothing when what
  // follows decides how the marker looks.
  void inline_text(bool at_end);  // passes on what it can of held_
  std::optional<size_t> escape(size_t i, bool at_end);
  std::optional<size_t> emphasis(size_t i, bool at_end);
  std::optional<size_t> link(size_t i, bool at_end);
  void print_up_to(size_t i);  // prints held_ between shown_ and i

  // Ending a line.
  void end_line(bool newline);
  void end_code_line(const char* nl);
  void end_fence_line(const char* nl);
  void end_prose_line(const char* nl);
  void table();
  void emit(std::string_view text, const char* extra = "");

  Print print_;
  int width_;
  Line kind_ = Line::Unknown;
  Inside inside_;
  std::string line_;   // the start of the line, until its kind is known, or all of a fence or table line
  std::string held_;   // inline text that isn't certain yet
  std::string rows_;   // the table so far
  std::string fence_;  // what closes the open code block, or ""
  char before_ = '\n';  // the last character before held_
  size_t shown_ = 0;     // how much of held_ is dealt with, while inline_text runs
};

}  // namespace ax
