// Approving a tool call: a short list chosen with the arrow keys, or with y, a, n or a number at once.
// Its last item takes what is typed into the prompt, and tells the model what to do instead.
#include <algorithm>

#include "axtui/text.hpp"
#include "axtui/widgets.hpp"
#include "ui/view.hpp"

using namespace axtui;

namespace ax::ui {

namespace {
bool blank(const std::string& s) { return s.find_first_not_of(" \n\t") == std::string::npos; }
}  // namespace

std::vector<View::Option> View::approval_options() const {
  std::vector<Option> out{{Option::Kind::Yes, "Yes", ""}};
  if (!always_.empty()) out.push_back({Option::Kind::Always, "Yes, and don't ask again", "for " + visible(always_)});
  out.push_back({Option::Kind::No, "No", ""});
  out.push_back({Option::Kind::Tell, "No, and tell pikachu what to do instead", ""});
  return out;
}

bool View::telling() const {
  const auto opts = approval_options();
  return !approval_.empty() && opts[std::min(approval_pick_, opts.size() - 1)].kind == Option::Kind::Tell;
}

void View::approve(const std::string& id, const std::string& always, const std::vector<DiffLine>& details) {
  Entry* e = tool(id);
  if (!e) return;
  if (e->call.diff.empty()) e->call.diff = details;
  e->pending = e->stale = true;
  approval_ = id;
  always_ = always;
  approval_pick_ = 0;
  // What was being typed is a message, not an answer. It comes back afterwards.
  draft_ = editor_.text();
  approval_seen_ = -1;
  editor_.set("");
  prompt_anchor_ = prompt_end_ = 0;
  show_approval_ = true;
  notify("Pikachu needs your approval");
}

void View::choose_option(size_t index) {
  const auto opts = approval_options();
  if (index >= opts.size()) return;
  approval_pick_ = index;
  switch (opts[index].kind) {
    case Option::Kind::Yes: return answer(Answer::Allow, "");
    case Option::Kind::Always: return answer(Answer::Always, "");
    case Option::Kind::No: return answer(Answer::Deny, "");
    case Option::Kind::Tell:
      if (!blank(editor_.text())) answer(Answer::Deny, editor_.text());  // nothing typed yet: wait for it
      return;
  }
}

void View::answer(Answer a, std::string feedback) {
  if (Entry* e = tool(approval_)) e->pending = false, e->stale = true;
  approval_.clear();
  editor_.set(draft_);
  prompt_anchor_ = prompt_end_ = editor_.cursor();
  draft_.clear();
  scroll_.follow = true;
  if (!feedback.empty()) add(Entry::Kind::User).text = feedback;
  backend_.answer(a, feedback);
}

bool View::approval_key(const Event& e) {
  const auto opts = approval_options();
  const size_t n = opts.size();
  size_t& at = approval_pick_;
  at = std::min(at, n - 1);
  if (e.key == Key::Up || e.is_ctrl('p') || (e.key == Key::Tab && e.shift)) {
    at = (at + n - 1) % n;
  } else if (e.key == Key::Down || e.is_ctrl('n') || e.key == Key::Tab) {
    at = (at + 1) % n;
  } else if (e.key == Key::Enter && !e.shift && !e.alt) {
    choose_option(at);
  } else if (e.key == Key::Char && e.text.size() == 1 && !telling()) {
    // Shortcuts while nothing is being typed; any other key starts telling pikachu what to do.
    const char c = e.text[0];
    auto find = [&](Option::Kind k) {
      for (size_t i = 0; i < n; ++i)
        if (opts[i].kind == k) return i;
      return n;
    };
    if (c == 'y' || c == 'Y') choose_option(find(Option::Kind::Yes));
    else if ((c == 'a' || c == 'A') && !always_.empty()) choose_option(find(Option::Kind::Always));
    else if (c == 'n' || c == 'N') choose_option(find(Option::Kind::No));
    else if (c >= '1' && c <= '9' && static_cast<size_t>(c - '1') < n) choose_option(static_cast<size_t>(c - '1'));
    else return at = find(Option::Kind::Tell), false;  // the editor takes the key
  } else {
    if (e.key == Key::Char && !telling()) at = n - 1;
    return false;  // stopping, scrolling, copying and editing work as usual
  }
  return true;
}

Node View::approval_panel() {
  const float ch = font_->advance();
  const Entry* e = tool(approval_);
  std::vector<Node> lines;
  lines.push_back(axtui::text("allow this " + (e ? visible(e->call.verb) : std::string("action")) + "?", t_.amber, true));
  const auto opts = approval_options();
  for (size_t i = 0; i < opts.size(); ++i) {
    const bool on = i == std::min(approval_pick_, opts.size() - 1);
    Node label = rich({{opts[i].label, on ? t_.strong : t_.fg, on}, {opts[i].detail.empty() ? "" : "  " + opts[i].detail, t_.muted}});
    lines.push_back(row({axtui::text(on ? "›" : "", t_.amber, true).width(ch * 2),
                         axtui::text(std::to_string(i + 1) + ".", on ? t_.amber : t_.faint).width(ch * 4),
                         std::move(label).clip().grow()})
                        .id("approve:" + std::to_string(i)));
  }
  return col(std::move(lines)).pad(ch, 0);
}

}  // namespace ax::ui
