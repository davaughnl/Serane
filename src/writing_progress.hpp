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
  // Where the scan of the input stands. Of JSON, only the top level's strings matter: the path and the text are there.
  struct Scan {
    int depth = 0;
    bool in_string = false, escaped = false, is_key = false;
    std::string key, text;  // text: the current JSON string or raw line, capped
  };

  void start(size_t block);
  void raw(char c);
  void outside_string(char c);
  void inside_string(char c);
  void end_string();
  void end_line(bool of_patch);
  void keep(char c);

  Report report_;
  Writing now_;
  Scan scan_;
  size_t block_ = static_cast<size_t>(-1);
  std::chrono::steady_clock::time_point reported_{};
};

}  // namespace ax
