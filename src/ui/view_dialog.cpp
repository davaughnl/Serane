// Choosing from a list, and answering a command's questions, in the place of the prompt's menus.
#include <algorithm>
#include <cmath>

#include "axtui/text.hpp"
#include "axtui/widgets.hpp"
#include "ui/blocks.hpp"
#include "ui/view.hpp"

using namespace axtui;

namespace ax::ui {

void View::choose(Choices choices) {
  if (choices.items.empty()) return;
  end_question();
  choices.selected = std::min(choices.selected, choices.items.size() - 1);
  choices_ = std::move(choices);
  asked_ = asked_ || choices_->replies;
  search_.clear();
  found_ = matching(choices_->items, "");
  menu_closed_ = true;
  scroll_.follow = true;
}

void View::pick(size_t index) {
  if (!choices_ || index >= choices_->items.size()) return;
  const std::string command = choices_->items[index].command;
  const bool replies = choices_->replies;
  choices_.reset();
  if (replies) return backend_.reply(command);
  picked_from_list_ = true;
  backend_.submit(command);
}

void View::close_picker() {
  const bool replies = choices_ && choices_->replies;
  choices_.reset();
  if (replies) return backend_.reply({});  // the command goes on; see dialog_done()
  // A command that only opened the picker leaves nothing behind.
  if (!entries_.empty() && entries_.back().kind == Entry::Kind::Command && entries_.back().pieces.empty()) entries_.pop_back();
}

void View::search(const std::string& query) {
  search_ = query;
  found_ = matching(choices_->items, query);
  if (!found_.empty()) choices_->selected = found_[0];
}

void View::picker_key(const Event& e, double now) {
  if (e.is_ctrl('c')) return close_picker();
  if (e.key == Key::Escape) return search_.empty() ? close_picker() : search("");
  const bool plain = e.key == Key::Char && !e.ctrl && !e.alt;
  // A number chooses at once, until a search has begun.
  if (plain && search_.empty() && e.text.size() == 1 && e.text[0] >= '1' && e.text[0] <= '9') {
    const size_t i = static_cast<size_t>(e.text[0] - '1');
    if (i < found_.size()) pick(found_[i]);
    return;
  }
  if (choices_->search && plain) return search(search_ + e.text);
  if (choices_->search && e.is_ctrl('u')) return search("");
  if (choices_->search && e.key == Key::Backspace && !search_.empty()) {
    size_t end = search_.size() - 1;
    while (end && (static_cast<unsigned char>(search_[end]) & 0xC0) == 0x80) --end;
    return search(search_.substr(0, end));
  }
  if (found_.empty()) return;
  const size_t n = found_.size();
  size_t at = static_cast<size_t>(std::find(found_.begin(), found_.end(), choices_->selected) - found_.begin());
  at = std::min(at, n - 1);
  if (e.key == Key::Up || e.is_ctrl('p') || (e.key == Key::Tab && e.shift)) at = (at + n - 1) % n;
  else if (e.key == Key::Down || e.is_ctrl('n') || e.key == Key::Tab) at = (at + 1) % n;
  else if (e.key == Key::PageUp) at = at > 8 ? at - 8 : 0;
  else if (e.key == Key::PageDown) at = std::min(n - 1, at + 8);
  else if (e.key == Key::Home) at = 0;
  else if (e.key == Key::End) at = n - 1;
  else if (e.key == Key::Enter && !e.shift && !e.alt) return enter(now);
  choices_->selected = found_[at];
}

// ---- a command's questions ----

void View::ask(const Question& question) {
  choices_.reset();
  end_question();
  question_ = question;
  asked_ = true;
  unsent_ = editor_.text();
  editor_.set(question.text);
  prompt_anchor_ = prompt_end_ = editor_.cursor();
  prompt_follow_ = true;
  scroll_.follow = true;
}

void View::busy(const std::string& title, const std::string& detail) {
  choices_.reset();
  end_question();
  busy_ = title;
  asked_ = true;
  busy_detail_ = detail;
  scroll_.follow = true;
}

// Puts back what was in the prompt before.
void View::end_question() {
  busy_.clear();
  if (!question_) return;
  question_.reset();
  editor_.set(unsent_);
  unsent_.clear();
  prompt_anchor_ = prompt_end_ = editor_.cursor();
}

void View::dialog_done() {
  if (choices_ && choices_->replies) choices_.reset();
  end_question();
  // A command that was only looked at leaves nothing behind.
  if (!choices_ && !entries_.empty() && entries_.back().kind == Entry::Kind::Command && entries_.back().pieces.empty() && asked_)
    entries_.pop_back();
  asked_ = false;
}

void View::question_key(const Event& e) {
  if (e.is_ctrl('c') || e.key == Key::Escape) {
    end_question();
    return backend_.reply({});
  }
  if (e.key == Key::Enter) {
    const std::string answer = trim(editor_.text());  // not take(), which would keep it among the earlier prompts
    if (answer.empty() && !question_->optional) return;
    end_question();
    return backend_.reply(answer);
  }
  if (e.key == Key::Up || e.key == Key::Down || e.key == Key::Tab) return;  // earlier prompts aren't answers
  // A secret is only shown as dots, so there is nothing to move around in.
  if (question_->secret && e.key != Key::Backspace && !(e.key == Key::Char && (!e.ctrl || e.is_ctrl('u')) && !e.alt)) return;
  editor_.handle(e);
  prompt_anchor_ = prompt_end_ = editor_.cursor();
  prompt_follow_ = true;
}

// ---- drawing ----

Node View::framed(std::vector<Node> lines) const {
  Node body = col(std::move(lines)).pad(font_->advance(), 0);
  return col({custom(0, std::round(font_->line_height() * 0.6f), [this](Paint& p, Rect r) {
                p.canvas.rect({r.x + p.font.advance(), std::round(r.y), r.w - p.font.advance() * 2, 1}, t_.line);
              }),
              std::move(body)});
}

// A title, numbered items, the current one ticked, and what is searched for.
Node View::picker() const {
  constexpr size_t kRows = 10;
  const float ch = font_->advance(), lh = font_->line_height();
  const Choices& c = *choices_;
  const size_t all = c.items.size(), n = found_.size(), rows = std::min(kRows, n);
  const size_t at = static_cast<size_t>(std::find(found_.begin(), found_.end(), c.selected) - found_.begin());
  const size_t first = std::min(at >= rows / 2 ? at - rows / 2 : 0, n - rows);
  size_t label_cols = 0;
  for (const Choice& i : c.items) label_cols = std::max<size_t>(label_cols, text_cols(visible(i.label)));
  const float number_w = ch * (all >= 100 ? 6 : all >= 10 ? 5 : 4);
  const float label_w = std::min(view_.w * 0.45f, ch * static_cast<float>(label_cols + 4));

  std::vector<Node> lines;
  lines.push_back(axtui::text(visible(c.title), t_.strong, true));
  if (!c.subtitle.empty()) lines.push_back(axtui::text(visible(c.subtitle), t_.muted));
  const bool searches = c.search && all > 9;  // a short list is quicker to read, but typing works there too
  if (searches || !search_.empty()) {
    lines.push_back(space(lh * 0.3f));
    lines.push_back(search_.empty() ? axtui::text("type to search", t_.faint)
                                    : rich({{"search ", t_.faint}, {visible(search_), t_.strong}, {"▏", blocks::brand(t_)}}));
  }
  lines.push_back(space(lh * 0.4f));
  // A list that scrolls, or did before the search, keeps its height.
  const bool scrolls = all > kRows;
  if (scrolls) lines.push_back(first > 0 ? axtui::text("    ↑ " + std::to_string(first) + " more", t_.faint) : space(lh));
  if (!n) lines.push_back(axtui::text("nothing matches", t_.muted));
  for (size_t row = first; row < first + rows; ++row) {
    const size_t i = found_[row];
    const Choice& item = c.items[i];
    const bool on = i == c.selected, now = static_cast<long>(i) == c.current;
    Node label = rich({{visible(item.label), on ? t_.strong : t_.fg, on}, {now ? "  ✓" : "", t_.green}});
    lines.push_back(axtui::row({axtui::text(on ? "›" : "", t_.blue, true).width(ch * 2),
                                axtui::text(std::to_string(row + 1) + ".", on ? t_.blue : t_.faint).width(number_w),
                                std::move(label).width(label_w), axtui::text(visible(item.detail), t_.muted).clip().grow()})
                        .id("item:" + std::to_string(i))
                        .pad(ch, 0));
  }
  if (scrolls)
    for (size_t i = std::max<size_t>(n, 1); i < kRows; ++i) lines.push_back(space(lh));
  const size_t after = n - first - rows;
  if (scrolls) lines.push_back(after > 0 ? axtui::text("    ↓ " + std::to_string(after) + " more", t_.faint) : space(lh));
  lines.push_back(space(lh * 0.4f));
  const bool numbers = all <= 9 && search_.empty();
  lines.push_back(rich({{"enter", t_.muted}, {" to select · ", t_.faint}, {numbers ? "1-" + std::to_string(n) : "↑↓", t_.muted},
                        {numbers ? " to choose · " : " to move · ", t_.faint}, {"esc", t_.muted},
                        {!search_.empty() ? " to clear the search" : c.replies ? " to go back" : " to cancel", t_.faint}}));
  return framed(std::move(lines));
}

// The question's title and what to know; the answer is typed in the prompt. Or what a command is busy with.
Node View::question_panel(double now) const {
  const float ch = font_->advance(), lh = font_->line_height();
  std::vector<Node> lines;
  if (!busy_.empty()) {
    lines.push_back(axtui::row({custom(ch * 8, std::round(ch * 1.9f), [this, now](Paint& p, Rect r) {
                                  blocks::wave(p.canvas, r, opt_.motion ? static_cast<float>(now) : 0.3f, t_);
                                }),
                                axtui::text(visible(busy_), t_.fg), axtui::text(visible(busy_detail_), t_.muted).clip().grow()})
                        .gap(ch * 1.5f).center());
    lines.push_back(space(lh * 0.4f));
    lines.push_back(rich({{"esc", t_.muted}, {" to stop", t_.faint}}));
    return framed(std::move(lines));
  }
  lines.push_back(axtui::text(visible(question_->title), t_.strong, true));
  if (!question_->subtitle.empty()) lines.push_back(axtui::text(visible(question_->subtitle), t_.muted));
  lines.push_back(space(lh * 0.4f));
  lines.push_back(rich({{"enter", t_.muted}, {question_->optional ? " to save, empty for none · " : " to save · ", t_.faint}, {"esc", t_.muted},
                        {" to go back", t_.faint}}));
  return framed(std::move(lines));
}

}  // namespace ax::ui
