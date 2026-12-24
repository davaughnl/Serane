// What is happening right now: the model's thinking, the file it's writing, a running command's output, and
// telling the user who has looked away that it's over.
#include <algorithm>

#include "axtui/text.hpp"
#include "display_path.hpp"
#include "notify.hpp"
#include "ui/prompt_layout.hpp"
#include "ui/view.hpp"

using namespace axtui;

namespace ax::ui {

namespace {
constexpr size_t kThoughtLines = 3, kOutputLines = 6, kMaxThought = 4000, kMaxLive = 4000;

std::string last_lines(const std::string& s, size_t count) {
  const size_t end = s.find_last_not_of(" \t\r\n");
  if (end == std::string::npos) return "";
  size_t start = end + 1;
  while (count-- > 0 && start != 0) {
    const size_t nl = start < 2 ? std::string::npos : s.rfind('\n', start - 2);
    start = nl == std::string::npos ? 0 : nl + 1;
  }
  return s.substr(start, end + 1 - start);
}
}  // namespace

void View::thinking(const std::string& delta) {
  thought_ += delta;
  if (thought_.size() > 2 * kMaxThought) {
    size_t cut = thought_.size() - kMaxThought;
    while (cut < thought_.size() && (static_cast<unsigned char>(thought_[cut]) & 0xC0) == 0x80) ++cut;
    thought_.erase(0, cut);
  }
  activity_.clear();
}

void View::writing(const std::string& what) {
  activity_ = what;
  if (!what.empty()) thought_.clear();
}

void View::tool_output(const std::string& id, const std::string& text) {
  Entry* e = tool(id);
  if (!e || e->open == 0) return;
  e->live += text;
  if (e->live.size() > 2 * kMaxLive) e->live.erase(0, e->live.size() - kMaxLive);  // only its last lines are shown
  e->stale = true;
}

// The end of its thinking, wrapped: enough to follow along. It isn't kept, as the reply says what matters.
Node View::thought_node() const {
  const float ch = font_->advance();
  std::string s;
  for (const char c : tilde_home(thought_))
    if (c != '*' && c != '`') s += c;  // headings in summaries are bold
  const size_t start = s.find_first_not_of(" \n"), end = s.find_last_not_of(" \n");
  if (start == std::string::npos) return space(0);
  s = visible(s.substr(start, end + 1 - start));
  const PromptLayout wrapped(s, static_cast<int>(view_.w / ch) - 2);
  std::vector<PromptLine> lines;
  for (const PromptLine& l : wrapped.lines)
    if (l.end > l.begin) lines.push_back(l);
  std::vector<Node> out;
  for (size_t i = lines.size() - std::min(kThoughtLines, lines.size()); i < lines.size(); ++i)
    out.push_back(axtui::text(s.substr(lines[i].begin, lines[i].end - lines[i].begin), t_.faint).clip());
  return col(std::move(out)).pad(ch, 0);
}

Node View::live_node(const Entry& e) const {
  const float ch = font_->advance();
  std::vector<Node> lines;
  const std::string s = visible(tilde_home(last_lines(e.live, kOutputLines)));
  for (size_t at = 0; at <= s.size();) {
    const size_t nl = std::min(s.find('\n', at), s.size());
    lines.push_back(axtui::text(s.substr(at, nl - at), t_.faint).clip());
    at = nl + 1;
  }
  return row({axtui::text("└", t_.faint).width(ch * 2), col(std::move(lines)).grow()}).indent(ch * 2);
}

bool View::away() const { return focused_ ? !*focused_ : last_frame_ - last_input_ >= kAwaySeconds; }

void View::notify(const std::string& what) {
  if (!away()) return;
  notified_ = what;
  if (term_) term_->write(notification(what));
}

}  // namespace ax::ui
