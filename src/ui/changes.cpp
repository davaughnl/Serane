#include "ui/changes.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "axtui/text.hpp"
#include "ui/blocks.hpp"

using namespace axtui;

namespace ax::ui {

namespace {
std::string counts(int added, int removed) {
  if (added < 0 || removed < 0) return "bin";
  return "+" + std::to_string(added) + " -" + std::to_string(removed);
}
}  // namespace

float ChangesPanel::width(float total) const {
  const float ch = font().advance();
  return std::round(std::clamp(total * 0.42f, ch * 48, ch * 100));
}

Color ChangesPanel::status_color(char status) const {
  const blocks::Palette pal = blocks::palette(t());
  switch (status) {
    case 'A': case '?': return pal.green;
    case 'D': return pal.coral;
    case 'R': return pal.violet;
    case 'U': return pal.cyan;
    default: return pal.teal;
  }
}

void ChangesPanel::select(size_t i) {
  if (!changes_ || changes_->files.empty()) return;
  selected_ = std::min(i, changes_->files.size() - 1);
  follow_ = true;
  if (changes_->files[selected_].path != path_) top_ = 0;
  path_ = changes_->files[selected_].path;
}

void ChangesPanel::scroll_diff(long lines) {
  const long n = numbered_ ? static_cast<long>(numbered_->lines.size()) : 0;
  top_ = std::clamp(top_ + lines, 0L, std::max(0L, n - diff_rows_));
}

void ChangesPanel::number(const FileDiff& d) {
  numbers_.assign(d.lines.size(), 0);
  int next = 0;
  for (size_t i = 0; i < d.lines.size(); ++i) {
    const DiffLine& l = d.lines[i];
    if (l.kind == '~') {
      if (const size_t plus = l.text.find(" +"); l.text.rfind("@@", 0) == 0 && plus != std::string::npos)
        next = std::atoi(l.text.c_str() + plus + 2);
    } else if (l.kind != '-') {
      numbers_[i] = next++;
    }
  }
}

bool ChangesPanel::paint(Paint& p, Rect r, bool focused, double) {
  changes_ = backend().changes();
  const float ch = font().advance(), lh = font().line_height();
  // Keep the same file chosen when the list is read again.
  if (changes_ && !changes_->files.empty()) {
    size_t found = std::min(selected_, changes_->files.size() - 1);
    for (size_t i = 0; i < changes_->files.size(); ++i)
      if (changes_->files[i].path == path_) found = i;
    selected_ = found;
    path_ = changes_->files[found].path;
  }
  std::string detail = !changes_ ? "reading…" : !changes_->repo ? "" : changes_->branch;
  if (changes_ && !changes_->files.empty())
    detail += (detail.empty() ? "" : " · ") + std::to_string(changes_->files.size()) + (changes_->files.size() == 1 ? " file" : " files");
  const Rect body = frame(p, r, title(), detail, blocks::palette(t()).cyan, focused);
  const float x = body.x + ch * 1.5f;

  if (!changes_ || !changes_->repo || changes_->files.empty()) {
    const std::string why = !changes_ ? "" : !changes_->repo ? changes_->error : "nothing has changed since the last commit";
    Node n = axtui::text(why, t().faint);
    layout(n, font(), body.w - ch * 3);
    axtui::paint(n, p, x, body.y);
    numbered_.reset();
    return false;
  }

  // Totals, then the files (up to two fifths of the height), then the chosen file's diff.
  Node total = rich({{"+" + std::to_string(changes_->added), t().green}, {"  -" + std::to_string(changes_->removed), t().red},
                     {"  since the last commit", t().faint}});
  layout(total, font(), body.w - ch * 3);
  axtui::paint(total, p, x, body.y);
  const float list_y = body.y + lh * 1.5f;
  const size_t want = changes_->files.size();
  file_rows_ = std::clamp<size_t>(want, 1, std::max<size_t>(3, static_cast<size_t>(body.h * 0.4f / lh)));
  files_at_ = {body.x, list_y, body.w, file_rows_ * lh};
  paint_files(p, files_at_, focused);

  const float rule_y = std::round(files_at_.bottom() + lh * 0.5f);
  p.canvas.rect({body.x + ch, rule_y, body.w - ch * 2, 1}, t().line);
  const ChangedFile& f = changes_->files[selected_];
  diff_ = backend().diff(f);
  if (diff_ && diff_->path == f.path) {
    if (diff_ != numbered_) number(*diff_), numbered_ = diff_;
  }
  Node name = rich({{f.status == '?' ? "new  " : "", t().green}, {visible(f.from.empty() ? f.path : f.from + " → " + f.path), t().strong, true}});
  name.one_line = true;
  layout(name, font(), body.w - ch * 3);
  axtui::paint(name, p, x, rule_y + lh * 0.5f);
  diff_at_ = {body.x, rule_y + lh * 1.9f, body.w, std::max(0.f, body.bottom() - rule_y - lh * 2.2f)};
  paint_diff(p, diff_at_);
  return false;
}

void ChangesPanel::paint_files(Paint& p, Rect r, bool focused) {
  const float ch = font().advance(), lh = font().line_height();
  const auto& files = changes_->files;
  if (follow_) keep_in_view(selected_, files.size(), file_rows_, first_);
  first_ = std::min(first_, files.size() > file_rows_ ? files.size() - file_rows_ : 0);
  p.canvas.push_clip(r);
  for (size_t i = first_; i < std::min(files.size(), first_ + file_rows_); ++i) {
    const ChangedFile& f = files[i];
    const float y = r.y + (i - first_) * lh;
    const bool on = i == selected_;
    if (on) p.canvas.rect({r.x + ch * 0.5f, y, r.w - ch, lh}, focused ? mix(t().panel, t().fg, 0.10f) : mix(t().panel, t().fg, 0.05f), ch * 0.3f);
    const float size = std::max(4.f, std::round(ch * 0.7f));
    blocks::block(p.canvas, r.x + ch * 1.5f, std::round(y + (lh - size) / 2), size, status_color(f.status));
    const std::string letter(1, f.status == '?' ? 'N' : f.status);
    Node line = row({axtui::text(letter, status_color(f.status), true).width(ch * 2),
                     axtui::text(visible(f.path), on ? t().strong : t().fg, on).clip().grow(),
                     axtui::text(f.staged ? "staged" : "", t().faint), axtui::text(counts(f.added, f.removed), t().muted)})
                    .gap(ch);
    layout(line, font(), r.w - ch * 5);
    axtui::paint(line, p, r.x + ch * 3, y);
  }
  p.canvas.pop_clip();
  if (files.size() > file_rows_) {  // where the list is, on its right edge
    const float h = std::max(lh * 0.5f, r.h * file_rows_ / files.size());
    const float y = r.y + (r.h - h) * first_ / (files.size() - file_rows_);
    p.canvas.rect({r.right() - ch * 0.5f, std::round(y), std::max(2.f, ch * 0.2f), std::round(h)}, t().faint);
  }
}

void ChangesPanel::paint_diff(Paint& p, Rect r) {
  const float ch = font().advance(), lh = font().line_height();
  diff_rows_ = std::max(1L, static_cast<long>(r.h / lh));
  const bool ready = numbered_ && numbered_->path == path_;
  if (!ready || numbered_->binary || numbered_->lines.empty()) {
    Node n = axtui::text(!ready ? "reading the diff…" : numbered_->binary ? "a binary file" : "no changes", t().faint);
    layout(n, font(), r.w - ch * 3);
    axtui::paint(n, p, r.x + ch * 1.5f, r.y);
    return;
  }
  const auto& lines = numbered_->lines;
  scroll_diff(0);
  const float gutter = ch * 5;
  p.canvas.push_clip(r);
  for (long i = top_; i < std::min<long>(static_cast<long>(lines.size()), top_ + diff_rows_); ++i) {
    const DiffLine& l = lines[static_cast<size_t>(i)];
    const float y = r.y + (i - top_) * lh;
    const bool changed = l.kind == '+' || l.kind == '-';
    const Color c = l.kind == '+' ? t().green : l.kind == '-' ? t().red : l.kind == '~' ? t().blue : t().muted;
    if (changed) p.canvas.rect({r.x + ch * 0.5f, y, r.w - ch, lh}, c.alpha(t().dark ? 0.10f : 0.12f));
    const int n = numbers_[static_cast<size_t>(i)];
    Node line = row({axtui::text(n ? std::to_string(n) : "", t().faint).width(gutter).align(Align::End),
                     axtui::text(changed ? std::string(1, l.kind) : " ", c).width(ch * 2),
                     axtui::text(visible(l.text), changed ? mix(t().fg, c, 0.35f) : l.kind == '~' ? c : t().muted).clip().grow()})
                    .gap(ch);
    layout(line, font(), r.w - ch * 2);
    axtui::paint(line, p, r.x + ch * 0.5f, y);
  }
  p.canvas.pop_clip();
  if (numbered_->cut && top_ + diff_rows_ >= static_cast<long>(lines.size())) {
    Node more = axtui::text("… longer than shown here", t().faint);
    layout(more, font(), r.w);
    axtui::paint(more, p, r.x + gutter, r.bottom());
  }
  if (static_cast<long>(lines.size()) > diff_rows_) {
    const float h = std::max(lh * 0.5f, r.h * diff_rows_ / lines.size());
    const float y = r.y + (r.h - h) * top_ / (static_cast<long>(lines.size()) - diff_rows_);
    p.canvas.rect({r.right() - ch * 0.5f, std::round(y), std::max(2.f, ch * 0.2f), std::round(h)}, t().faint);
  }
}

bool ChangesPanel::key(const Event& e) {
  changes_ = backend().changes();
  const size_t n = changes_ ? changes_->files.size() : 0;
  if ((e.key == Key::Up || e.is_ctrl('p')) && n) select((selected_ + n - 1) % n);
  else if ((e.key == Key::Down || e.is_ctrl('n')) && n) select((selected_ + 1) % n);
  else if (e.key == Key::PageUp) scroll_diff(-std::max(1L, diff_rows_ - 2));
  else if (e.key == Key::PageDown) scroll_diff(std::max(1L, diff_rows_ - 2));
  else if (e.key == Key::Home) top_ = 0;
  else if (e.key == Key::End) scroll_diff(1L << 30);
  else if (e.is_ctrl('r')) backend().reload();
  else return e.key == Key::Up || e.key == Key::Down;  // with nothing to choose, arrows still stay here
  return true;
}

void ChangesPanel::mouse(const Event& e, Rect) {
  const bool wheel = e.mouse == Event::Mouse::WheelUp || e.mouse == Event::Mouse::WheelDown;
  const int dir = e.mouse == Event::Mouse::WheelUp ? -1 : 1;
  if (wheel && files_at_.contains(e.x, e.y) && changes_) {
    const size_t n = changes_->files.size();
    follow_ = false;
    if (dir < 0 && first_ > 0) --first_;
    else if (dir > 0 && first_ + file_rows_ < n) ++first_;
    return;
  }
  if (wheel) return scroll_diff(dir * 3);
  if (e.mouse == Event::Mouse::Press && e.button == 0 && files_at_.contains(e.x, e.y))
    select(first_ + static_cast<size_t>((e.y - files_at_.y) / font().line_height()));
}

}  // namespace ax::ui
