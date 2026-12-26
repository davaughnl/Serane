#include "writing_progress.hpp"

#include "tools.hpp"

namespace ax {

namespace {

constexpr size_t kMaxText = 1024;  // enough for a path or a patch's header line
constexpr auto kReportEvery = std::chrono::milliseconds(100);

struct Phrase {
  std::string_view tool;
  const char* verb;
  const char* without_file;  // follows the verb until the file is known; null if the verb says it all
};
constexpr Phrase kPhrases[] = {{"write_file", "writing ", "a file"}, {"edit_file", "editing ", "a file"},
                               {"apply_patch", "patching ", "files"}, {"exec", "writing a script", nullptr},
                               {"bash", "writing a command", nullptr}};

// The file a patch's header line names, or "".
std::string_view patched_file(std::string_view line) {
  for (const std::string_view head : {"*** Add File: ", "*** Update File: ", "*** Delete File: "})
    if (line.starts_with(head)) return line.substr(head.size());
  return {};
}

}  // namespace

std::string describe(const Writing& w) {
  for (const Phrase& phrase : kPhrases) {
    if (w.tool != phrase.tool) continue;
    std::string what = phrase.verb;
    if (phrase.without_file) {
      const std::string file = visible(w.target.substr(w.target.find_last_of('/') + 1));
      what += file.empty() ? phrase.without_file : file;
    }
    if (w.lines) what += " · " + std::to_string(w.lines) + (w.lines == 1 ? " line" : " lines");
    return what;
  }
  return "";
}

void WritingProgress::start(size_t block) {
  block_ = block;
  now_ = {};
  scan_ = {};
  reported_ = {};
}

void WritingProgress::keep(char c) {
  if (scan_.text.size() < kMaxText) scan_.text += c;
}

// Counts a line; in a patch, its headers also say which file.
void WritingProgress::end_line(bool of_patch) {
  ++now_.lines;
  if (of_patch)
    if (const std::string_view file = patched_file(scan_.text); !file.empty()) now_.target = file;
  scan_.text.clear();
}

void WritingProgress::raw(char c) {
  if (c == '\n') end_line(true);
  else keep(c);
}

void WritingProgress::outside_string(char c) {
  if (c == '"') {
    scan_.in_string = true;
    scan_.text.clear();
  } else if (c == '{' || c == '[') {
    scan_.is_key = ++scan_.depth == 1;
  } else if (c == '}' || c == ']') {
    --scan_.depth;
  } else if (scan_.depth == 1 && (c == ',' || c == ':')) {
    scan_.is_key = c == ',';
  }
}

void WritingProgress::inside_string(char c) {
  if (scan_.escaped) {
    scan_.escaped = false;
    if (c == 'n') end_line(now_.tool == "apply_patch");
    else keep(c);
  } else if (c == '\\') {
    scan_.escaped = true;
  } else if (c == '"') {
    end_string();
  } else {
    keep(c);
  }
}

void WritingProgress::end_string() {
  scan_.in_string = false;
  if (scan_.depth != 1) return;
  if (scan_.is_key) scan_.key = scan_.text;
  else if (scan_.key == "path") now_.target = scan_.text;
}

void WritingProgress::feed(size_t block, const std::string& tool, bool is_raw, std::string_view text) {
  if (block != block_) start(block);
  now_.tool = tool;  // Chat Completions may send the name in parts
  for (const char c : text) {
    if (is_raw) raw(c);
    else if (scan_.in_string) inside_string(c);
    else outside_string(c);
  }
  const auto time = std::chrono::steady_clock::now();
  if (time - reported_ < kReportEvery) return;
  reported_ = time;
  report_(now_);
}

}  // namespace ax
