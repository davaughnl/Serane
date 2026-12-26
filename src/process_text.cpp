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

namespace {

// Appends `run` copies of `line`, which ends in a newline, or one and a count of the rest if that is shorter.
// Short runs and blank lines are kept as they are.
void append_run(std::string& out, std::string_view line, size_t run) {
  out.append(line);
  const size_t repeats = run - 1;
  if (run >= 3 && line.find_first_not_of(" \t\n") != std::string_view::npos) {
    const std::string note = "... [the line above repeats " + std::to_string(repeats) + " more times] ...\n";
    if (note.size() < repeats * line.size()) {
      out += note;
      return;
    }
  }
  for (size_t i = 0; i < repeats; ++i) out.append(line);
}

}  // namespace

// Folds runs of identical lines (after caveman's repetition folding).
std::string fold_repeats(const std::string& text) {
  std::string_view rest(text);
  std::string out;
  out.reserve(text.size());
  for (size_t end; (end = rest.find('\n')) != std::string_view::npos;) {
    const std::string_view line = rest.substr(0, end + 1);
    size_t run = 1;
    while (rest.substr(run * line.size(), line.size()) == line) ++run;
    append_run(out, line, run);
    rest.remove_prefix(run * line.size());
  }
  out.append(rest);  // the last, unfinished line
  return out;
}

}  // namespace process_detail

namespace {

// Where byte `c` leads from inside an escape sequence, all of which is dropped.
template <class State>
State after_escape_byte(State state, unsigned char c) {
  switch (state) {
    case State::Escape:
      if (c == '[') return State::Csi;
      if (c == ']' || c == 'P' || c == 'X' || c == '^' || c == '_') return State::String;
      return c >= 0x20 && c <= 0x2F ? State::Charset : State::Text;
    case State::Charset: return c >= 0x20 && c <= 0x2F ? state : State::Text;
    case State::Csi:
      if (c >= 0x40 && c <= 0x7E) return State::Text;
      return c == 0x1B ? State::Escape : state;
    case State::String:
      if (c == 0x07) return State::Text;
      return c == 0x1B ? State::StringEscape : state;
    case State::StringEscape: return c == '\\' ? State::Text : State::String;
    case State::Text: break;
  }
  return state;
}

// Takes the last character, all of its UTF-8 bytes, off a line.
void erase_last_char(std::string& line) {
  while (!line.empty() && (static_cast<unsigned char>(line.back()) & 0xC0) == 0x80) line.pop_back();
  if (!line.empty()) line.pop_back();
}

}  // namespace

void TtyCleaner::feed(std::string_view in, std::string& out) {
  for (const char ch : in) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (state_ != State::Text) {
      state_ = after_escape_byte(state_, c);
    } else if (c == 0x1B) {
      state_ = State::Escape;
    } else if (c == '\r') {
      cr_ = true;
    } else if (c == '\n') {
      if (cr_ && keep_crlf_) line_.push_back('\r');  // a line ending, not a redraw
      cr_ = false;
      line_.push_back('\n');
      flush(out);
    } else if (c == '\b') {
      erase_last_char(line_);
    } else if (c == '\t' || (c >= 0x20 && c != 0x7F)) {
      if (cr_) line_.clear();  // what follows a lone carriage return draws over the line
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
