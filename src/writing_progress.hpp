// Follows a tool call's input while the model writes it, so a long one shows its file and line count.
#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

namespace ax {

struct Writing {
  std::string tool;    // such as "write_file"
  std::string target;  // the file once known, or ""
  size_t lines = 0;    // of its text so far
};

// "writing app.ts · 120 lines", or "" for a call too short to say anything about.
std::string describe(const Writing& w);

class WritingProgress {
 public:
  using Report = std::function<void(const Writing&)>;
  explicit WritingProgress(Report report) : report_(std::move(report)) {}

  // More of a call's input: JSON, or with `raw` the text itself. Reports at most ten times a second.
  void feed(size_t block, const std::string& tool, bool raw, std::string_view text);
  void reset() { start(static_cast<size_t>(-1)); }  // before another reply

 private:
  void start(size_t block);
  void json(char c);
  void raw(char c);
  void line_done(const std::string& line);

  Report report_;
  Writing now_;
  size_t block_ = static_cast<size_t>(-1);
  std::chrono::steady_clock::time_point reported_{};
  // Of JSON, only the top level's strings matter: that's where the path and the text are.
  int depth_ = 0;
  bool in_string_ = false, escaped_ = false, is_key_ = false;
  std::string key_, text_;  // text_: the current JSON string or raw line, capped
};

}  // namespace ax
