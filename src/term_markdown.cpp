#include "term_markdown.hpp"

#include <algorithm>
#include <cctype>
#include <utility>
#include <vector>

#include "term_ui.hpp"
#include "util.hpp"

namespace ax {

namespace {
constexpr size_t kMaxLink = 600;
constexpr size_t kMaxTable = 1 << 16;

bool space(char c) { return c == ' ' || c == '\t' || c == '\n'; }
bool word(char c) { return std::isalnum(static_cast<unsigned char>(c)) || static_cast<unsigned char>(c) >= 0x80; }

// Table cells: spaces and tabs only, newlines are structure.
std::string trimmed_cell(const std::string& s) { return trimmed(s, " \t"); }

// Columns, near enough for aligning: characters from the wide scripts and emoji take two.
int columns(std::string_view s) {
  int n = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if ((c & 0xC0) == 0x80) continue;
    n += (c >= 0xE3 && c <= 0xED) || c >= 0xF0 ? 2 : 1;
  }
  return n;
}

std::vector<std::string> cells(const std::string& row) {
  std::vector<std::string> out;
  std::string cell;
  bool code = false;
  const std::string s = trimmed_cell(row);
  for (size_t i = s.rfind('|', 0) == 0 ? 1 : 0; i < s.size(); ++i) {
    if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == '|') {
      cell += s[++i];
    } else if (s[i] == '|' && !code) {
      out.push_back(trimmed_cell(cell));
      cell.clear();
    } else {
      code ^= s[i] == '`';
      cell += s[i];
    }
  }
  if (!trimmed_cell(cell).empty()) out.push_back(trimmed_cell(cell));
  return out;
}

bool is_rule(const std::vector<std::string>& row) {
  return !row.empty() && std::all_of(row.begin(), row.end(), [](const std::string& c) {
    return c.find('-') != std::string::npos && c.find_first_not_of(":-") == std::string::npos;
  });
}

// A cell without its markers, so its width is what is seen.
std::string plain(const std::string& s) {
  std::string out;
  TermMarkdown md([&out](const std::string&, std::string_view t) { out += t; });
  md.feed("x " + s);  // so that it's never taken for a heading or a list
  md.finish();
  return out.substr(2);
}
}  // namespace

void TermMarkdown::emit(std::string_view text, const char* extra) {
  if (text.empty()) return;
  std::string style = extra;
  if (heading_ || bold_) style += ansi::bold;
  if (italic_) style += ansi::italic;
  if (code_) style += ansi::cyan;
  if (quote_) style += ansi::dim;
  print_(style, text);
}

void TermMarkdown::feed(std::string_view text) {
  for (const char c : text) character(c);
  if (kind_ == Line::Text) inline_text(false);
}

void TermMarkdown::character(char c) {
  if (c == '\r') return;
  if (c == '\n') return end_line(true);
  switch (kind_) {
    case Line::Unknown:
      line_ += c;
      start_line();
      break;
    case Line::Text: held_ += c; break;
    case Line::Code: line_ += c; break;
    case Line::Fence:
    case Line::Table: line_ += c; break;
  }
}

void TermMarkdown::start_line() {
  if (!fence_.empty()) {
    // Code is passed on at once, unless the line may close the block.
    const std::string s = trimmed_cell(line_);
    if (s.empty() || (s.size() < fence_.size() && fence_.compare(0, s.size(), s) == 0) || s.rfind(fence_, 0) == 0) return;
    print_(ansi::cyan, line_);
    line_.clear();
    kind_ = Line::Text;
    code_ = true;
    return;
  }
  const size_t indent = line_.find_first_not_of(' ');
  if (indent == std::string::npos) return;
  const std::string s = line_.substr(indent), spaces = line_.substr(0, indent);
  auto text = [&](const std::string& rest) {
    kind_ = Line::Text;
    held_ = rest;
    line_.clear();
  };
  if (s[0] == '|') {
    kind_ = Line::Table;
    return;
  }
  if (!rows_.empty()) table();
  if (s[0] == '`' || s[0] == '~') {
    if (s.find_first_not_of(s[0]) != std::string::npos && s.size() <= 3) return text(line_);
    if (s.size() >= 3) kind_ = Line::Fence;
    return;
  }
  if (s[0] == '#') {
    const size_t n = s.find_first_not_of('#');
    if (n == std::string::npos && s.size() <= 6) return;
    if (n == std::string::npos || n > 6 || s[n] != ' ') return text(line_);
    heading_ = true;
    return text("");
  }
  if (s[0] == '>') {
    if (s.size() < 2) return;
    print_(ansi::dim, spaces + "│ ");
    quote_ = true;
    return text(s[1] == ' ' ? "" : s.substr(1));
  }
  if (s[0] == '-' || s[0] == '*' || s[0] == '+') {
    if (s.size() < 2) return;
    if (s[1] != ' ') {
      // "---" on a line of its own is a rule, and "**" starts bold text.
      if (s[0] == '-' && s.find_first_not_of('-') == std::string::npos) return;
      return text(line_);
    }
    print_("", spaces + "• ");
    before_ = ' ';
    return text("");
  }
  text(line_);
}

void TermMarkdown::inline_text(bool at_end) {
  size_t shown = 0, i = 0;
  auto pass = [&](size_t to) {
    emit(std::string_view(held_).substr(shown, to - shown));
    if (to > 0) before_ = held_[to - 1];
  };
  auto keep = [&](size_t from) { held_.erase(0, from); };
  if (!fence_.empty()) {  // in a code block nothing means anything
    print_(ansi::cyan, held_);
    held_.clear();
    return;
  }
  while (i < held_.size()) {
    const char c = held_[i];
    const char prev = i ? held_[i - 1] : before_;
    if (c == '`') {
      pass(i);
      code_ = !code_;
      shown = ++i;
    } else if (code_) {
      ++i;
    } else if (c == '\\') {
      if (i + 1 >= held_.size() && !at_end) return pass(i), keep(i);
      if (i + 1 < held_.size() && std::ispunct(static_cast<unsigned char>(held_[i + 1]))) {
        pass(i);
        shown = i + 1;
        i += 2;
      } else ++i;
    } else if (c == '*' || c == '_') {
      size_t n = 1;
      while (i + n < held_.size() && held_[i + n] == c) ++n;
      if (i + n >= held_.size() && !at_end) return pass(i), keep(i);  // what comes next decides
      const char next = i + n < held_.size() ? held_[i + n] : '\n';
      // As in snake_case and 2 * 3, these are only markers next to a word's edge.
      const bool opens = !space(next) && (c == '*' || !word(prev)), closes = !space(prev) && (c == '*' || !word(next));
      const bool strong = n >= 2, em = n == 1 || n == 3;
      const bool ok = n <= 3 && (!strong || (bold_ ? closes : opens)) && (!em || (italic_ ? closes : opens));
      if (ok) {
        pass(i);
        if (strong) bold_ = !bold_;
        if (em) italic_ = !italic_;
        shown = i + n;
      }
      i += n;
    } else if (c == '[') {
      const size_t close = held_.find(']', i), end = close == std::string::npos ? close : held_.find(')', close);
      const bool complete = close != std::string::npos && end != std::string::npos && held_[close + 1] == '(';
      const bool may = close == std::string::npos || close + 1 >= held_.size() || held_[close + 1] == '(';
      if (!complete && may && !at_end && held_.size() - i < kMaxLink) return pass(i), keep(i);
      if (!complete) {
        ++i;
        continue;
      }
      pass(i);
      const std::string label = held_.substr(i + 1, close - i - 1), url = held_.substr(close + 2, end - close - 2);
      emit(plain(label), ansi::underline);
      // A link to a file is named after it already.
      if (url.find("://") != std::string::npos && url != label) emit(" (" + url + ")", ansi::dim);
      i = shown = end + 1;
      before_ = ')';
    } else {
      ++i;
    }
  }
  pass(held_.size());
  held_.clear();
}

void TermMarkdown::end_line(bool newline) {
  const char* nl = newline ? "\n" : "";
  if (!fence_.empty() && kind_ == Line::Unknown) {
    if (trimmed_cell(line_).rfind(fence_, 0) == 0) fence_.clear();
    else print_(ansi::cyan, line_ + nl);
  } else if (kind_ == Line::Fence) {
    const std::string s = trimmed_cell(line_);
    const size_t n = std::min(s.find_first_not_of(s[0]), s.size());
    if (s.find('`', n) != std::string::npos) {  // code in a line of text
      kind_ = Line::Text;
      held_ = line_;
      inline_text(true);
      print_("", nl);
    } else {
      fence_ = s.substr(0, n);
    }
  } else if (kind_ == Line::Table) {
    rows_ += line_ + "\n";
    if (rows_.size() > kMaxTable) table();
  } else {
    if (!rows_.empty()) table();
    if (kind_ == Line::Unknown && line_.size() >= 3 && line_.find_first_not_of('-') == std::string::npos) {
      print_(ansi::dim, std::string("────────") + nl);
    } else {
      if (kind_ == Line::Unknown) held_ = line_;
      inline_text(true);
      print_("", nl);
    }
  }
  kind_ = Line::Unknown;
  line_.clear();
  held_.clear();
  heading_ = quote_ = bold_ = italic_ = code_ = false;
  before_ = '\n';
}

void TermMarkdown::table() {
  std::vector<std::vector<std::string>> rows;
  const std::string source = std::exchange(rows_, "");
  bool ruled = false;
  for (size_t at = 0; at < source.size();) {
    const size_t nl = source.find('\n', at);
    auto row = cells(source.substr(at, nl - at));
    if (rows.size() == 1 && is_rule(row)) ruled = true;
    else rows.push_back(std::move(row));
    at = nl + 1;
  }
  std::vector<int> widths;
  for (auto& row : rows)
    for (size_t i = 0; i < row.size(); ++i) {
      row[i] = plain(row[i]);
      if (i >= widths.size()) widths.push_back(0);
      widths[i] = std::max(widths[i], columns(row[i]));
    }
  int total = 0;
  for (const int w : widths) total += w + 3;
  // Lines of pipes that aren't a table, and tables that would wrap, are clearer as they came.
  if (!ruled || (width_ > 0 && total > width_)) return print_("", source);
  for (size_t r = 0; r < rows.size(); ++r) {
    for (size_t i = 0; i < widths.size(); ++i) {
      const std::string cell = i < rows[r].size() ? rows[r][i] : "";
      if (i) print_(ansi::dim, " │ ");
      print_(r == 0 ? ansi::bold : "", cell);
      if (i + 1 < widths.size()) print_("", std::string(static_cast<size_t>(widths[i] - columns(cell)), ' '));
    }
    print_("", "\n");
    if (r > 0) continue;
    std::string rule;
    for (size_t i = 0; i < widths.size(); ++i) {
      if (i) rule += "─┼─";
      for (int n = 0; n < widths[i]; ++n) rule += "─";
    }
    print_(ansi::dim, rule + "\n");
  }
}

void TermMarkdown::finish() {
  if (kind_ != Line::Unknown || !line_.empty()) end_line(false);
  if (!rows_.empty()) table();
  fence_.clear();
}

}  // namespace ax
