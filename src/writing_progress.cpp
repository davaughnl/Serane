#include "writing_progress.hpp"

#include "tools.hpp"

namespace ax {

namespace {
constexpr auto kEvery = std::chrono::milliseconds(100);
constexpr size_t kMaxPath = 1024;

std::string file_name(const std::string& path) { return path.substr(path.find_last_of('/') + 1); }

// The file a patch's header line names, or "".
std::string patched_file(const std::string& line) {
  for (const std::string_view head : {"*** Add File: ", "*** Update File: ", "*** Delete File: "})
    if (line.rfind(head, 0) == 0) return line.substr(head.size());
  return "";
}
}  // namespace

std::string describe(const Writing& w) {
  const std::string file = visible(file_name(w.target));
  const std::string lines = w.lines ? std::to_string(w.lines) + (w.lines == 1 ? " line" : " lines") : "";
  std::string what;
  if (w.tool == "write_file") what = "writing " + (file.empty() ? "a file" : file);
  else if (w.tool == "edit_file") what = "editing " + (file.empty() ? "a file" : file);
  else if (w.tool == "apply_patch") what = "patching " + (file.empty() ? "files" : file);
  else if (w.tool == "exec") what = "writing a script";
  else if (w.tool == "bash") what = "writing a command";
  else return "";
  return what + (lines.empty() ? "" : " · " + lines);
}

void WritingProgress::reset() {
  now_ = {};
  block_ = static_cast<size_t>(-1);
  reported_ = {};
}

void WritingProgress::json(char c) {
  if (!in_string_) {
    if (c == '"') {
      in_string_ = true;
      value_.clear();
    } else if (c == '{' || c == '[') {
      ++depth_;
      is_key_ = depth_ == 1;
    } else if (c == '}' || c == ']') {
      --depth_;
    } else if (depth_ == 1 && c == ',') {
      is_key_ = true;
    } else if (depth_ == 1 && c == ':') {
      is_key_ = false;
    }
    return;
  }
  if (escaped_) {
    escaped_ = false;
    if (c == 'n') {
      ++now_.lines;
      if (const std::string file = patched_file(value_); !file.empty() && now_.tool == "apply_patch") now_.target = file;
      value_.clear();
      return;
    }
  } else if (c == '\\') {
    escaped_ = true;
    return;
  } else if (c == '"') {
    in_string_ = false;
    if (depth_ != 1) return;
    if (is_key_) key_ = value_;
    else if (key_ == "path") now_.target = value_;
    return;
  }
  if (value_.size() < kMaxPath) value_ += c;
}

void WritingProgress::raw(char c) {
  if (c != '\n') {
    if (line_.size() < kMaxPath) line_ += c;
    return;
  }
  ++now_.lines;
  if (const std::string file = patched_file(line_); !file.empty()) now_.target = file;
  line_.clear();
}

void WritingProgress::feed(size_t block, const std::string& tool, bool is_raw, std::string_view text) {
  if (block != block_) {
    block_ = block;
    now_ = {tool, "", 0};
    depth_ = 0;
    in_string_ = escaped_ = is_key_ = false;
    key_.clear(), value_.clear(), line_.clear();
    reported_ = {};
  }
  now_.tool = tool;  // Chat Completions may send the name in parts
  for (const char c : text) is_raw ? raw(c) : json(c);
  const auto time = std::chrono::steady_clock::now();
  if (time - reported_ < kEvery) return;
  reported_ = time;
  report_(now_);
}

}  // namespace ax
