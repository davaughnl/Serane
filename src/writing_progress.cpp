#include "writing_progress.hpp"

#include "tools.hpp"

namespace ax {

namespace {
constexpr size_t kMaxText = 1024;  // enough for a path or a patch's header line
}

std::string describe(const Writing& w) {
  const std::string file = visible(w.target.substr(w.target.find_last_of('/') + 1));
  const auto on = [&](const char* verb, const char* otherwise) { return verb + (file.empty() ? otherwise : file); };
  std::string what;
  if (w.tool == "write_file") what = on("writing ", "a file");
  else if (w.tool == "edit_file") what = on("editing ", "a file");
  else if (w.tool == "apply_patch") what = on("patching ", "files");
  else if (w.tool == "exec") what = "writing a script";
  else if (w.tool == "bash") what = "writing a command";
  else return "";
  if (w.lines) what += " · " + std::to_string(w.lines) + (w.lines == 1 ? " line" : " lines");
  return what;
}

void WritingProgress::start(size_t block) {
  block_ = block;
  now_ = {};
  depth_ = 0;
  in_string_ = escaped_ = is_key_ = false;
  key_.clear(), text_.clear();
  reported_ = {};
}

// Counts a line, and takes the file from a patch's header.
void WritingProgress::line_done(const std::string& line) {
  ++now_.lines;
  for (const std::string_view head : {"*** Add File: ", "*** Update File: ", "*** Delete File: "})
    if (line.rfind(head, 0) == 0 && line.size() > head.size()) now_.target = line.substr(head.size());
}

void WritingProgress::json(char c) {
  if (!in_string_) {
    if (c == '"') in_string_ = true, text_.clear();
    else if (c == '{' || c == '[') is_key_ = ++depth_ == 1;
    else if (c == '}' || c == ']') --depth_;
    else if (depth_ == 1 && (c == ',' || c == ':')) is_key_ = c == ',';
    return;
  }
  if (escaped_) {
    escaped_ = false;
    if (c == 'n') {
      if (now_.tool == "apply_patch") line_done(text_);
      else ++now_.lines;
      text_.clear();
      return;
    }
  } else if (c == '\\') {
    escaped_ = true;
    return;
  } else if (c == '"') {
    in_string_ = false;
    if (depth_ != 1) return;
    if (is_key_) key_ = text_;
    else if (key_ == "path") now_.target = text_;
    return;
  }
  if (text_.size() < kMaxText) text_ += c;
}

void WritingProgress::raw(char c) {
  if (c == '\n') line_done(text_), text_.clear();
  else if (text_.size() < kMaxText) text_ += c;
}

void WritingProgress::feed(size_t block, const std::string& tool, bool is_raw, std::string_view text) {
  if (block != block_) start(block);
  now_.tool = tool;  // Chat Completions may send the name in parts
  for (const char c : text) is_raw ? raw(c) : json(c);
  const auto time = std::chrono::steady_clock::now();
  if (time - reported_ < std::chrono::milliseconds(100)) return;
  reported_ = time;
  report_(now_);
}

}  // namespace ax
