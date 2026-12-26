#include "term_markdown.hpp"

#include <algorithm>
#include <cctype>
#include <numeric>
#include <utility>
#include <vector>

#include "term_ui.hpp"
#include "util.hpp"

namespace ax {

namespace {

constexpr size_t kMaxLink = 600;
constexpr size_t kMaxTable = 1 << 16;
constexpr std::string_view kBlank = " \t\n";

bool space(char c) { return kBlank.find(c) != std::string_view::npos; }
bool word(char c) { return std::isalnum(static_cast<unsigned char>(c)) || static_cast<unsigned char>(c) >= 0x80; }

// Spaces and tabs only: newlines are structure.
std::string without_margins(const std::string& s) { return trimmed(s, " \t"); }

bool only(std::string_view s, char c) { return s.find_first_not_of(c) == std::string_view::npos; }

// How many of `c` stand in a row from `at`.
size_t run_of(std::string_view s, char c, size_t at = 0) {
  return std::min(s.find_first_not_of(c, at), s.size()) - at;
}

// Columns, near enough for aligning: characters from the wide scripts and emoji take two.
int columns(std::string_view s) {
  return std::accumulate(s.begin(), s.end(), 0, [](int n, char byte) {
    const unsigned char c = static_cast<unsigned char>(byte);
    if ((c & 0xC0) == 0x80) return n;  // inside a character
    const bool wide = (c >= 0xE3 && c <= 0xED) || c >= 0xF0;
    return n + (wide ? 2 : 1);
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

using Row = std::vector<std::string>;

// The cells of one "| a | b |" line. A | that is escaped or inside `code` is text.
Row split_row(const std::string& line) {
  const std::string s = without_margins(line);
  Row row(1);
  bool code = false;
  for (size_t i = s.starts_with('|') ? 1 : 0; i < s.size(); ++i) {
    if (s.compare(i, 2, "\\|") == 0) {
      row.back() += s[++i];
    } else if (s[i] == '|' && !code) {
      row.emplace_back();
    } else {
      if (s[i] == '`') code = !code;
      row.back() += s[i];
    }
  }
  for (std::string& cell : row) cell = without_margins(cell);
  if (row.back().empty()) row.pop_back();  // after the closing |
  return row;
}

// The |---|:-:| line under a table's headings.
bool is_rule(const Row& row) {
  return !row.empty() && std::all_of(row.begin(), row.end(), [](const std::string& c) {
    return c.find('-') != std::string::npos && c.find_first_not_of(":-") == std::string::npos;
  });
}

struct Table {
  std::vector<Row> rows;    // cells as they are seen; the rule is left out
  std::vector<int> widths;  // of each column
  bool ruled = false;       // there was a rule under the first row

  explicit Table(std::string_view source) {
    for (size_t at = 0; at < source.size();) {
      const size_t nl = source.find('\n', at);
      Row row = split_row(std::string(source.substr(at, nl - at)));
      at = nl + 1;
      if (rows.size() == 1 && is_rule(row)) {
        ruled = true;
        continue;
      }
      rows.push_back(std::move(row));
    }
    for (Row& row : rows) {
      if (row.size() > widths.size()) widths.resize(row.size(), 0);
      for (size_t i = 0; i < row.size(); ++i) {
        row[i] = plain(row[i]);
        widths[i] = std::max(widths[i], columns(row[i]));
      }
    }
  }

  int width() const {
    return std::accumulate(widths.begin(), widths.end(), 0, [](int total, int w) { return total + w + 3; });
  }

  std::string rule() const {
    std::string out;
    for (size_t i = 0; i < widths.size(); ++i) {
      if (i) out += "─┼─";
      for (int n = 0; n < widths[i]; ++n) out += "─";
    }
    return out + "\n";
  }

  void draw_row(const Row& row, const char* style, const TermMarkdown::Print& print) const {
    for (size_t i = 0; i < widths.size(); ++i) {
      const std::string cell = i < row.size() ? row[i] : std::string();
      if (i) print(ansi::dim, " │ ");
      print(style, cell);
      const bool last = i + 1 == widths.size();
      if (!last) print("", std::string(static_cast<size_t>(widths[i] - columns(cell)), ' '));
    }
    print("", "\n");
  }

  void draw(const TermMarkdown::Print& print) const {
    for (size_t r = 0; r < rows.size(); ++r) {
      draw_row(rows[r], r == 0 ? ansi::bold : "", print);
      if (r == 0) print(ansi::dim, rule());
    }
  }
};

}  // namespace

void TermMarkdown::emit(std::string_view text, const char* extra) {
  if (text.empty()) return;
  std::string style = extra;
  const std::pair<bool, const char*> styles[] = {{inside_.heading || inside_.bold, ansi::bold},
                                                 {inside_.italic, ansi::italic},
                                                 {inside_.code, ansi::cyan},
                                                 {inside_.quote, ansi::dim}};
  for (const auto& [on, code] : styles)
    if (on) style += code;
  print_(style, text);
}

void TermMarkdown::feed(std::string_view text) {
  for (const char c : text) character(c);
  if (kind_ == Line::Text) inline_text(false);
}

void TermMarkdown::finish() {
  if (kind_ != Line::Unknown || !line_.empty()) end_line(false);
  if (!rows_.empty()) table();
  fence_.clear();
}

void TermMarkdown::character(char c) {
  if (c == '\r') return;
  if (c == '\n') {
    end_line(true);
  } else if (kind_ == Line::Text) {
    held_ += c;
  } else {
    line_ += c;
    if (kind_ == Line::Unknown) classify();
  }
}

void TermMarkdown::begin_text(std::string rest) {
  kind_ = Line::Text;
  held_ = std::move(rest);
  line_.clear();
}

void TermMarkdown::classify() {
  if (!fence_.empty()) return classify_in_fence();
  const size_t margin = line_.find_first_not_of(' ');
  if (margin == std::string::npos) return;
  const std::string indent = line_.substr(0, margin), start = line_.substr(margin);
  const char first = start.front();
  if (first == '|') {
    kind_ = Line::Table;
    return;
  }
  if (!rows_.empty()) table();
  switch (first) {
    case '`':
    case '~':
      if (!only(start, first) && start.size() <= 3) return begin_text(line_);
      if (start.size() >= 3) kind_ = Line::Fence;
      return;
    case '#': return classify_heading(start);
    case '>': return classify_quote(indent, start);
    case '-':
    case '*':
    case '+': return classify_bullet(indent, start);
    default: begin_text(line_);
  }
}

// Code is passed on at once, unless the line may close the block.
void TermMarkdown::classify_in_fence() {
  const std::string s = without_margins(line_);
  const bool closing = s.starts_with(fence_) || std::string_view(fence_).starts_with(s);
  if (s.empty() || closing) return;
  print_(ansi::code_block, line_);
  begin_text("");
  inside_.code = true;
}

void TermMarkdown::classify_heading(const std::string& start) {
  const size_t level = run_of(start, '#');
  if (level == start.size() && level <= 6) return;  // more may come
  if (level == start.size() || level > 6 || start[level] != ' ') return begin_text(line_);
  inside_.heading = true;
  begin_text("");
}

void TermMarkdown::classify_quote(const std::string& indent, const std::string& start) {
  if (start.size() < 2) return;
  print_(ansi::dim, indent + "│ ");
  inside_.quote = true;
  begin_text(start[1] == ' ' ? std::string() : start.substr(1));
}

void TermMarkdown::classify_bullet(const std::string& indent, const std::string& start) {
  if (start.size() < 2) return;
  if (start[1] == ' ') {
    print_("", indent + "• ");
    before_ = ' ';
    return begin_text("");
  }
  // "---" on a line of its own is a rule, and "**" starts bold text.
  if (start[0] == '-' && only(start, '-')) return;
  begin_text(line_);
}

void TermMarkdown::print_up_to(size_t i) {
  emit(std::string_view(held_).substr(shown_, i - shown_));
  if (i > 0) before_ = held_[i - 1];
}

void TermMarkdown::inline_text(bool at_end) {
  if (!fence_.empty()) {  // in a code block nothing means anything
    print_(ansi::code_block, held_);
    held_.clear();
    return;
  }
  shown_ = 0;
  for (size_t i = 0; i < held_.size();) {
    const char c = held_[i];
    std::optional<size_t> next = i + 1;
    if (c == '`') {
      print_up_to(i);
      inside_.code = !inside_.code;
      shown_ = i + 1;
    } else if (!inside_.code) {
      if (c == '\\') next = escape(i, at_end);
      else if (c == '*' || c == '_') next = emphasis(i, at_end);
      else if (c == '[') next = link(i, at_end);
    }
    if (!next) {  // keep it from here on for later
      print_up_to(i);
      held_.erase(0, i);
      return;
    }
    i = *next;
  }
  print_up_to(held_.size());
  held_.clear();
}

std::optional<size_t> TermMarkdown::escape(size_t i, bool at_end) {
  if (i + 1 >= held_.size()) return at_end ? std::optional<size_t>(i + 1) : std::nullopt;
  if (!std::ispunct(static_cast<unsigned char>(held_[i + 1]))) return i + 1;
  print_up_to(i);
  shown_ = i + 1;  // the backslash goes, what it escapes stays
  return i + 2;
}

std::optional<size_t> TermMarkdown::emphasis(size_t i, bool at_end) {
  const char marker = held_[i];
  const size_t n = run_of(held_, marker, i), after = i + n;
  if (after >= held_.size() && !at_end) return std::nullopt;
  if (n > 3) return after;
  const char prev = i ? held_[i - 1] : before_;
  const char next = after < held_.size() ? held_[after] : '\n';
  // As in snake_case and 2 * 3, these are only markers next to a word's edge.
  const bool opens = !space(next) && (marker == '*' || !word(prev));
  const bool closes = !space(prev) && (marker == '*' || !word(next));
  const bool strong = n >= 2, light = n != 2;
  const auto fits = [&](bool already) { return already ? closes : opens; };
  if ((strong && !fits(inside_.bold)) || (light && !fits(inside_.italic))) return after;
  print_up_to(i);
  inside_.bold ^= strong;
  inside_.italic ^= light;
  shown_ = after;
  return after;
}

std::optional<size_t> TermMarkdown::link(size_t i, bool at_end) {
  constexpr auto none = std::string::npos;
  const size_t close = held_.find(']', i);
  const bool target_may_follow = close == none || close + 1 >= held_.size() || held_[close + 1] == '(';
  const size_t end = close == none ? none : held_.find(')', close);
  if (end == none || held_[close + 1] != '(') {
    if (target_may_follow && !at_end && held_.size() - i < kMaxLink) return std::nullopt;
    return i + 1;
  }
  print_up_to(i);
  const std::string label = held_.substr(i + 1, close - i - 1), url = held_.substr(close + 2, end - close - 2);
  emit(plain(label), ansi::underline);
  // A file link's label already names it, so only URLs are shown.
  if (url.find("://") != none && url != label) emit(" (" + url + ")", ansi::dim);
  shown_ = end + 1;
  before_ = ')';
  return end + 1;
}

void TermMarkdown::end_line(bool newline) {
  const char* nl = newline ? "\n" : "";
  if (!fence_.empty() && kind_ == Line::Unknown) {
    end_code_line(nl);
  } else if (kind_ == Line::Fence) {
    end_fence_line(nl);
  } else if (kind_ == Line::Table) {
    rows_ += line_ + "\n";
    if (rows_.size() > kMaxTable) table();
  } else {
    end_prose_line(nl);
  }
  kind_ = Line::Unknown;
  inside_ = {};
  line_.clear();
  held_.clear();
  before_ = '\n';
}

// A line of a code block that was held back because it looked like the end of it.
void TermMarkdown::end_code_line(const char* nl) {
  if (without_margins(line_).starts_with(fence_)) fence_.clear();
  else print_(ansi::code_block, line_ + nl);
}

void TermMarkdown::end_fence_line(const char* nl) {
  const std::string s = without_margins(line_);
  const size_t length = run_of(s, s[0]);
  if (s.find('`', length) == std::string::npos) {
    fence_ = s.substr(0, length);
    return;
  }
  // Code in a line of text.
  kind_ = Line::Text;
  held_ = line_;
  inline_text(true);
  print_("", nl);
}

void TermMarkdown::end_prose_line(const char* nl) {
  if (!rows_.empty()) table();
  if (kind_ == Line::Unknown) {
    if (line_.size() >= 3 && only(line_, '-')) return print_(ansi::dim, std::string("────────") + nl);
    held_ = line_;
  }
  inline_text(true);
  print_("", nl);
}

void TermMarkdown::table() {
  const std::string source = std::exchange(rows_, "");
  const Table table(source);
  // Lines of pipes that aren't a table, and tables that would wrap, are clearer as they came.
  if (!table.ruled || (width_ > 0 && table.width() > width_)) return print_("", source);
  table.draw(print_);
}

}  // namespace ax
