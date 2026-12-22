// Draws a reply's markdown in a terminal as it streams in: headings, bold, code, lists, links, quotes and tables.
// Text is passed on as soon as it's certain how it looks, so only a line that starts like a table, and a link,
// wait for their end.
#pragma once

#include <functional>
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
  void character(char c);
  void start_line();              // decides what kind of line line_ starts
  void inline_text(bool at_end);  // passes on what it can of held_
  void end_line(bool newline);
  void table();
  void emit(std::string_view text, const char* extra = "");

  enum class Line { Unknown, Text, Fence, Code, Table };
  Print print_;
  int width_;
  Line kind_ = Line::Unknown;
  std::string line_;   // the start of the line, until its kind is known, or all of a fence or table line
  std::string held_;   // inline text that isn't certain yet
  std::string rows_;   // the table so far
  std::string fence_;  // what closes the open code block, or ""
  char before_ = '\n';  // the last character before held_
  bool heading_ = false, quote_ = false, bold_ = false, italic_ = false, code_ = false;
};

}  // namespace ax
