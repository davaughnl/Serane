// Shaping command output for the model: whole characters, folded repeats, plain terminal text.
#include "process_internal.hpp"

namespace ax {

namespace process_detail {

// How many bytes at the end are the start of an unfinished UTF-8 character.
size_t unfinished_utf8(const std::string& s) {
  for (size_t n = 1; n <= 3 && n <= s.size(); ++n) {
    const unsigned char c = static_cast<unsigned char>(s[s.size() - n]);
    if ((c & 0xC0) == 0x80) continue;
    const size_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
    return need > n ? n : 0;
  }
  return 0;
}

// Runs of 3 or more identical lines become the line once and a count, like
// caveman's repetition folding, when that is shorter. Blank lines are left alone.
std::string fold_repeats(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  size_t pos = 0;
  while (pos < text.size()) {
    size_t end = text.find('\n', pos);
    if (end == std::string::npos) {  // the last, unfinished line
      out.append(text, pos, std::string::npos);
      break;
    }
    const std::string_view line(text.data() + pos, end - pos);
    size_t next = end + 1, run = 1;
    while (next + line.size() < text.size() && text[next + line.size()] == '\n' &&
           std::string_view(text.data() + next, line.size()) == line) {
      next += line.size() + 1;
      ++run;
    }
    out.append(line);
    out += '\n';
    const std::string note = "... [the line above repeats " + std::to_string(run - 1) + " more times] ...\n";
    if (run >= 3 && line.find_first_not_of(" \t") != std::string_view::npos && note.size() < (run - 1) * (line.size() + 1))
      out += note;
    else
      for (size_t i = 1; i < run; ++i) (out.append(line)) += '\n';
    pos = next;
  }
  return out;
}

}  // namespace process_detail

// ---------------------------------------------------------------- terminal text

void TtyCleaner::feed(std::string_view in, std::string& out) {
  for (const char ch : in) {
    const unsigned char c = static_cast<unsigned char>(ch);
    switch (state_) {
      case State::Escape:
        state_ = c == '[' ? State::Csi
                 : c == ']' || c == 'P' || c == 'X' || c == '^' || c == '_' ? State::String
                 : c >= 0x20 && c <= 0x2F ? State::Charset : State::Text;
        continue;
      case State::Charset:
        if (c < 0x20 || c > 0x2F) state_ = State::Text;
        continue;
      case State::Csi:
        if (c >= 0x40 && c <= 0x7E) state_ = State::Text;
        else if (c == 0x1B) state_ = State::Escape;
        continue;
      case State::String:
        if (c == 0x07) state_ = State::Text;
        else if (c == 0x1B) state_ = State::StringEscape;
        continue;
      case State::StringEscape:
        state_ = c == '\\' ? State::Text : State::String;
        continue;
      case State::Text:
        break;
    }
    if (c == 0x1B) {
      state_ = State::Escape;
    } else if (c == '\r') {
      cr_ = true;
    } else if (c == '\n') {
      if (cr_ && keep_crlf_) line_.push_back('\r');  // a line ending, not a redraw
      cr_ = false;
      line_.push_back('\n');
      flush(out);
    } else if (c == '\b') {
      while (!line_.empty() && (static_cast<unsigned char>(line_.back()) & 0xC0) == 0x80) line_.pop_back();
      if (!line_.empty()) line_.pop_back();
    } else if (c == '\t' || (c >= 0x20 && c != 0x7F)) {
      if (cr_) line_.clear();
      cr_ = false;
      line_.push_back(ch);
      if (line_.size() >= 4096 && !unfinished_utf8(line_)) flush(out);
    }
  }
}

void TtyCleaner::flush(std::string& out) {
  out += line_;
  line_.clear();
}

}  // namespace ax
