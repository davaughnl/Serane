// Drawing the view: the conversation, the empty screen's wordmark, and the prompt with what's around it.
#include <algorithm>
#include <cmath>
#include <cstdio>

#include "axtui/markdown.hpp"
#include "axtui/text.hpp"
#include "axtui/widgets.hpp"
#include "ui/blocks.hpp"
#include "ui/logo.hpp"
#include "ui/prompt_layout.hpp"
#include "ui/tilde_screen.hpp"
#include "ui/view.hpp"

using namespace axtui;

namespace ax::ui {

namespace {
constexpr int kMaxCols = 112, kMenuRows = 8, kPreviewLines = 12, kPromptLines = 8;

std::string seconds(double s) {
  char b[32];
  if (s >= 60) std::snprintf(b, sizeof b, "%dm %02ds", static_cast<int>(s) / 60, static_cast<int>(s) % 60);
  else std::snprintf(b, sizeof b, "%.1fs", s);
  return b;
}

std::string tokens(long n) {
  char b[32];
  if (n >= 1000000) std::snprintf(b, sizeof b, "%.1fM", n / 1e6);
  else if (n >= 1000) std::snprintf(b, sizeof b, "%.0fk", n / 1e3);
  else std::snprintf(b, sizeof b, "%ld", n);
  return b;
}

// A small square in the gutter, where a line of text would have its marker.
Node mark(Color color, float ch, float lh) {
  return custom(ch * 2, lh, [color, ch](Paint& p, Rect r) {
    const float size = std::max(2.f, std::round(ch * 0.62f));
    p.canvas.rect({std::round(r.x), std::round(r.y + (r.h - size) / 2), size, size}, color);
  });
}

Rect find(const Node& n, const std::string& id) {
  if (n.id_ == id) return n.rect;
  for (const Node& c : n.children)
    if (Rect r = find(c, id); r.w > 0) return r;
  return {};
}
}  // namespace

Color View::color(Tone tone) const {
  switch (tone) {
    case Tone::Plain: return t_.fg;
    case Tone::Muted: return t_.muted;
    case Tone::Faint: return t_.faint;
    case Tone::Strong: return t_.strong;
    case Tone::Warn: return t_.amber;
    case Tone::Error: return t_.red;
    case Tone::Good: return t_.green;
  }
  return t_.fg;
}

Rect View::button_rect(const std::string& id) const {
  Rect r = find(bottom_, id);
  if (r.w > 0) r.x += view_.x - font_->advance(), r.y += bottom_y_;
  return r;
}

// ---- the conversation ----

Node View::build(const Entry& e, size_t index) const {
  const float ch = font_->advance(), lh = font_->line_height();
  if (e.kind == Entry::Kind::User)
    return row({mark(blocks::brand(t_), ch, lh), axtui::text(visible(e.text), t_.strong, true).grow()});
  if (e.kind == Entry::Kind::Reply) return col({markdown(e.text, {t_, ch, lh})}).indent(ch * 2);
  if (e.kind == Entry::Kind::Command) {
    // Quiet, as in Claude Code: the command, and what it said hanging under it.
    std::vector<Node> parts{row({axtui::text("›", t_.faint).width(ch * 2), axtui::text(visible(e.text), t_.muted).grow()})};
    if (!e.pieces.empty()) {
      std::vector<Span> spans;
      for (const Styled& s : e.pieces)
        spans.push_back({visible(s.text), s.tone == Tone::Plain ? t_.fg : color(s.tone), s.tone == Tone::Strong});
      parts.push_back(row({axtui::text("└", t_.faint).width(ch * 2), rich(std::move(spans)).grow()}).indent(ch * 2));
    }
    return col(std::move(parts));
  }
  if (e.kind == Entry::Kind::Note) {
    std::vector<Span> spans;
    for (const Styled& s : e.pieces) spans.push_back({visible(s.text), color(s.tone), s.tone == Tone::Strong});
    return col({rich(std::move(spans))}).indent(ch * 2);
  }

  const bool done = e.open == 0 && !e.pending;
  const Color mark = e.pending ? t_.amber : !done ? t_.blue : e.result.failed ? t_.red : t_.faint;
  // Someone approving a tool call has to see all of it, so only finished ones are cut short.
  Node what = axtui::text(visible(e.call.target), e.pending ? t_.strong : t_.fg, e.pending);
  if (!e.pending && !e.expanded) what.one_line = true;
  const bool more = !e.result.output.empty() || !e.call.diff.empty();
  const bool open = e.pending || e.expanded || (done && e.result.failed && more);
  std::vector<Node> head;
  head.push_back(axtui::text(open ? "▾" : "▸", mark).width(ch * 2));
  head.push_back(axtui::text(e.call.verb + " ", e.pending ? t_.amber : t_.muted));
  head.push_back(std::move(what).grow());
  long plus = 0, minus = 0;
  for (const DiffLine& d : e.call.diff) plus += d.kind == '+', minus += d.kind == '-';
  if (plus) head.push_back(axtui::text("  +" + std::to_string(plus), t_.green));
  if (minus) head.push_back(axtui::text("  -" + std::to_string(minus), t_.red));
  if (done && e.result.failed) head.push_back(axtui::text("  failed", t_.red));
  if (done && e.result.seconds >= 0.1) head.push_back(axtui::text("  " + seconds(e.result.seconds), t_.faint));

  std::vector<Node> parts;
  parts.push_back(row(std::move(head)).id(more && done ? "tool:" + std::to_string(index) : ""));
  if (open && !e.call.diff.empty()) {
    std::vector<Node> lines;
    for (const DiffLine& d : e.call.diff) {
      const bool changed = d.kind == '+' || d.kind == '-';
      const Color c = d.kind == '+' ? t_.green : d.kind == '-' ? t_.red : t_.muted;
      Node l = row({axtui::text(changed ? std::string(1, d.kind) : " ", c).width(ch * 2),
                    axtui::text(visible(d.text), !changed ? (d.kind == '~' ? t_.fg : t_.muted) : mix(t_.fg, c, 0.35f)).grow()});
      Node box = col({std::move(l)}).pad(ch, 0);
      lines.push_back(!changed ? std::move(box) : std::move(box).fill(c.alpha(t_.dark ? 0.10f : 0.12f), ch * 0.3f));
    }
    parts.push_back(space(lh * 0.35f));
    parts.push_back(col(std::move(lines)).indent(ch));
  }
  if (open && done && !e.result.output.empty()) {
    std::string out = visible(e.result.output);
    if (!e.expanded) {
      size_t end = 0;
      int n = 0;
      while (n < kPreviewLines && (end = out.find('\n', end)) != std::string::npos) ++n, ++end;
      if (end != std::string::npos) out = out.substr(0, end) + "…";
    }
    parts.push_back(row({axtui::text("└", t_.faint).width(ch * 2), axtui::text(out, t_.muted).grow()}).indent(ch * 2));
  }
  return col(std::move(parts)).indent(ch * 2);
}

void View::relayout() {
  const float ch = font_->advance(), lh = font_->line_height();
  // All text shares these edges. Panels reach one character past them.
  const float room = std::max(ch, area_.w - ch * 6);
  view_.w = std::floor(std::min(room, kMaxCols * ch));
  view_.x = std::floor(area_.x + (area_.w - view_.w) / 2);
  if (view_.w != laid_w_)
    for (Entry& e : entries_) e.stale = true;
  laid_w_ = view_.w;
  float y = 0;
  for (size_t i = 0; i < entries_.size(); ++i) {
    Entry& e = entries_[i];
    if (e.stale) {
      e.node = build(e, i);
      e.h = layout(e.node, *font_, view_.w);
      e.stale = false;
    }
    if (i) {
      // Tool calls in a row sit together. Everything else gets some air.
      const Entry::Kind before = entries_[i - 1].kind;
      const bool together = e.kind == Entry::Kind::Tool && before == Entry::Kind::Tool;
      const bool commands = e.kind == Entry::Kind::Command && before == Entry::Kind::Command;
      y += e.kind == Entry::Kind::User ? lh * 1.5f
           : commands                   ? lh * 0.5f
           : together                   ? (e.pending ? lh * 0.6f : lh * 0.1f)
           : e.kind == Entry::Kind::Command ? lh * 1.0f
                                            : lh * 0.7f;
    }
    e.y = y = std::round(y);
    y += e.h;
  }
  content_h_ = y;
}

// ---- the empty screen ----

bool View::paint_hero(Paint& p, Rect r, double now) const {
  const float age = opt_.motion ? static_cast<float>(now - first_frame_) : 100;
  return blocks::splash(p.canvas, r, t_, age, mouse_x_, mouse_y_);
}

// ---- around the prompt ----

std::string View::doing() const {
  for (auto e = entries_.rbegin(); e != entries_.rend(); ++e)
    if (e->kind == Entry::Kind::Tool && e->open) {
      const std::string& v = e->call.verb;
      return v == "read" ? "reading" : v == "edit" ? "editing" : v == "write" ? "writing" : v == "patch" ? "patching" : v == "run" ? "running"
                                                                                                   : v;
    }
  return !entries_.empty() && entries_.back().kind == Entry::Kind::Reply ? "writing" : "thinking";
}

std::string View::hint(double now) const {
  if (now < quit_until_) return "ctrl-c again to quit";
  if (now < message_until_) return message_;
  if (focus_) return focus_->hint();
  if (!approval_.empty()) return telling() ? "enter send   ↑↓ choose   esc stop" : "↑↓ choose   enter confirm   esc stop";
  if (choices_) return "";  // the picker says
  if (auto m = menu()) return m->files ? "↑↓ move   tab, enter choose   esc close" : "↑↓ move   tab complete   enter run   esc close";
  if (!queued_.empty()) return "↑ take back   esc stop";
  if (running_) return "esc stop";
  return "/ commands   @ files";
}

Node View::bottom(double now) {
  const float ch = font_->advance(), lh = font_->line_height();
  const bool asking = !approval_.empty();
  std::vector<Node> out;
  if (choices_ && !asking) {
    out.push_back(picker());
    out.push_back(space(lh * 0.6f));
  } else if (auto m = menu()) {
    std::vector<MenuItem> items;
    for (const Item& i : m->items) items.push_back({(m->files ? "@" : "/") + visible(i.id), visible(i.detail), ""});
    const float label = m->files ? view_.w * 0.8f : std::min(14 * ch, view_.w * 0.4f);
    out.push_back(axtui::menu({t_, ch, lh}, items, picked_, kMenuRows, label, m->empty));
    out.push_back(space(lh * 0.5f));
  }
  if (running_ && !asking) {
    const std::string time = std::to_string(static_cast<int>(now - started_)) + "s";
    out.push_back(row({custom(ch * 8, std::round(ch * 1.9f), [this, now](Paint& p, Rect r) {
                         blocks::wave(p.canvas, r, opt_.motion ? static_cast<float>(now) : 0.3f, t_);
                       }),
                       axtui::text(doing(), t_.muted), axtui::text(time, t_.faint)})
                      .gap(ch * 1.5f).pad(ch, 0).center());
    out.push_back(space(lh * 0.5f));
  }
  for (const std::string& q : queued_)
    out.push_back(row({axtui::text("next", t_.faint).width(ch * 6), axtui::text(visible(q), t_.muted).clip().grow()}).pad(ch, 0));
  if (asking) {
    out.push_back(approval_panel());
    out.push_back(space(lh * 0.35f));
  }

  if (update_shown()) {
    out.push_back(update_bar());
    out.push_back(space(lh * 0.5f));
  }

  // The prompt.
  const Color accent = asking ? t_.red : blocks::brand(t_);
  const float inner = view_.w - ch * 2;
  prompt_cols_ = std::max(2, static_cast<int>(inner / ch));
  const std::string& text = editor_.text();
  PromptLayout wrapped(text, prompt_cols_);
  prompt_count_ = static_cast<int>(wrapped.lines.size());
  const int cursor_line = wrapped.line_for(editor_.cursor());
  if (prompt_follow_) {
    if (cursor_line < prompt_top_) prompt_top_ = cursor_line;
    if (cursor_line >= prompt_top_ + kPromptLines) prompt_top_ = cursor_line - kPromptLines + 1;
  }
  prompt_top_ = std::clamp(prompt_top_, 0, std::max(0, prompt_count_ - kPromptLines));
  std::string shown;
  for (int i = prompt_top_; i < std::min(prompt_count_, prompt_top_ + kPromptLines); ++i) {
    const auto& visual = wrapped.lines[i];
    shown += (i > prompt_top_ ? "\n" : "") + text.substr(visual.begin, visual.end - visual.begin);
  }
  const bool empty = editor_.empty();
  const char* ask = !asking ? (running_ ? "add a follow-up" : "ask anything")
                    : telling() ? "tell pikachu what to do instead, then enter" : "or type what to do instead";
  const int line = cursor_line - prompt_top_;
  const int column = axtui::text_cols(std::string_view(text).substr(wrapped.lines[cursor_line].begin, editor_.cursor() - wrapped.lines[cursor_line].begin));
  const int visible_lines = std::min(kPromptLines, prompt_count_ - prompt_top_);
  std::vector<Rect> highlights;
  const size_t selected_start = std::min({prompt_anchor_, prompt_end_, text.size()});
  const size_t selected_end = std::min(std::max(prompt_anchor_, prompt_end_), text.size());
  for (int i = prompt_top_; i < std::min(prompt_count_, prompt_top_ + kPromptLines); ++i) {
    const auto& visual = wrapped.lines[i];
    const size_t lo = std::max(visual.begin, selected_start), hi = std::min(visual.end, selected_end);
    if (hi <= lo) continue;
    const int x = axtui::text_cols(std::string_view(text).substr(visual.begin, lo - visual.begin));
    const int width = axtui::text_cols(std::string_view(text).substr(lo, hi - lo));
    highlights.push_back({x * ch, (i - prompt_top_) * lh, width * ch, lh});
  }
  Node field = custom(0, 0, [this, line, column, accent, visible_lines, highlights](Paint& p, Rect r) {
    const float a = p.font.advance(), h = p.font.line_height();
    prompt_rect_ = {r.x, r.y, prompt_cols_ * a, visible_lines * h};
    for (Rect highlight : highlights) {
      highlight.x += r.x; highlight.y += r.y;
      p.canvas.rect(highlight, accent.alpha(0.35f));
    }
    if (line < 0 || line >= visible_lines) return;
    caret_x_ = r.x + column * a;
    caret_y_ = r.y + (line + 0.5f) * h;
    p.canvas.rect({caret_x_, r.y + line * h + h * 0.16f, std::max(2.f, std::round(a * 0.16f)), h * 0.68f}, accent, a * 0.08f);
  });
  out.push_back(col({row({mark(accent, ch, lh), std::move(field),
                          (empty ? axtui::text(std::string(" ") + ask, t_.faint).clip() : axtui::text(shown, t_.fg)).grow()})})
                    .pad(ch, std::round(lh * 0.45f)).fill(t_.panel, ch));
  out.push_back(space(lh * 0.35f));

  // The footer. Shorter on narrow windows, so it stays on one line.
  std::vector<Node> foot;
  foot.push_back(axtui::text(visible(backend_.model()), t_.muted).clip());
  if (const std::string d = backend_.detail(); !d.empty()) foot.push_back(axtui::text(visible(d), t_.faint).clip());
  foot.push_back(spacer());
  const bool wide = view_.w > ch * 76;
  foot.push_back(axtui::text(hint(now), now < quit_until_ ? t_.amber : t_.faint).clip());
  if (window_ > 0 && view_.w > ch * 48) {
    const float full = std::min(1.f, static_cast<float>(used_) / window_);
    const Color on = full > 0.85f ? t_.red : blocks::brand(t_);
    foot.push_back(custom(ch * 9, lh, [this, full, on](Paint& q, Rect r) { blocks::meter(q.canvas, r, full, 12, t_, on); }));
    if (wide) foot.push_back(axtui::text(tokens(used_) + " of " + tokens(window_), t_.faint));
  }
  out.push_back(row(std::move(foot)).gap(ch * 2).pad(ch, 0));
  return col(std::move(out));
}

// A list to choose from, in the place of the prompt's menus: a title, numbered items, the current one ticked.
Node View::picker() const {
  constexpr size_t kRows = 10;
  const float ch = font_->advance(), lh = font_->line_height();
  const Choices& c = *choices_;
  const size_t n = c.items.size(), rows = std::min(kRows, n);
  const size_t first = std::min(c.selected >= rows / 2 ? c.selected - rows / 2 : 0, n - rows);
  size_t label_cols = 0;
  for (const Choice& i : c.items) label_cols = std::max<size_t>(label_cols, text_cols(visible(i.label)));
  const float number_w = ch * (n >= 10 ? 5 : 4);
  const float label_w = std::min(view_.w * 0.45f, ch * static_cast<float>(label_cols + 4));

  std::vector<Node> lines;
  lines.push_back(axtui::text(visible(c.title), t_.strong, true));
  if (!c.subtitle.empty()) lines.push_back(axtui::text(visible(c.subtitle), t_.muted));
  lines.push_back(space(lh * 0.4f));
  // Space for "more" lines only in a list that scrolls, where they keep its height steady.
  const bool scrolls = n > rows;
  if (scrolls) lines.push_back(first > 0 ? axtui::text("    ↑ " + std::to_string(first) + " more", t_.faint) : space(lh));
  for (size_t i = first; i < first + rows; ++i) {
    const Choice& item = c.items[i];
    const bool on = i == c.selected, now = static_cast<long>(i) == c.current;
    Node label = rich({{visible(item.label), on ? t_.strong : t_.fg, on}, {now ? "  ✓" : "", t_.green}});
    lines.push_back(row({axtui::text(on ? "›" : "", t_.blue, true).width(ch * 2),
                         axtui::text(std::to_string(i + 1) + ".", on ? t_.blue : t_.faint).width(number_w),
                         std::move(label).width(label_w), axtui::text(visible(item.detail), t_.muted).clip().grow()})
                        .id("item:" + std::to_string(i))
                        .pad(ch, 0));
  }
  const size_t after = n - first - rows;
  if (scrolls) lines.push_back(after > 0 ? axtui::text("    ↓ " + std::to_string(after) + " more", t_.faint) : space(lh));
  lines.push_back(space(lh * 0.4f));
  lines.push_back(rich({{"enter", t_.muted}, {" to select · ", t_.faint}, {n <= 9 ? "1-" + std::to_string(n) : "↑↓", t_.muted},
                        {n <= 9 ? " to choose · " : " to move · ", t_.faint}, {"esc", t_.muted}, {" to cancel", t_.faint}}));
  // Set apart from the conversation by a rule, as a panel that belongs to the prompt.
  Node body = col(std::move(lines)).pad(ch, 0);
  return col({custom(0, std::round(lh * 0.6f), [this](Paint& p, Rect r) {
                p.canvas.rect({r.x + p.font.advance(), std::round(r.y), r.w - p.font.advance() * 2, 1}, t_.line);
              }),
              std::move(body)});
}

// ---- each frame ----

void View::paint_conversation(Paint& p, double dt) {
  Canvas& c = p.canvas;
  const float ch = font_->advance(), lh = font_->line_height();
  const float W = area_.w;
  scroll_.fit(view_.h, content_h_);
  scroll_.step(dt, opt_.motion);
  const float scrolled = static_cast<float>(scroll_.y), limit = static_cast<float>(scroll_.limit());
  offset_ = std::max(0.f, std::floor(view_.h - content_h_));
  const float top = std::round(view_.y + offset_ - scrolled);
  c.push_clip({area_.x, view_.y, W, view_.h});
  for (const Entry& e : entries_) {
    const float y = top + e.y;
    if (y + e.h < view_.y || y > view_.bottom()) continue;
    if (!dragging_ && view_.contains(mouse_x_, mouse_y_))
      if (const std::string* id = hit(e.node, mouse_x_ - view_.x, mouse_y_ - y)) {
        Rect r = find(e.node, *id);
        c.rect({view_.x + r.x - ch, y + r.y, r.w + ch * 2, r.h}, t_.panel, ch * 0.5f);
      }
    Selection s = select_;
    s.y0 -= e.y;
    s.y1 -= e.y;
    paint_selection(e.node, p, view_.x, y, s, t_.blue.alpha(0.35f));
    paint(e.node, p, view_.x, y);
  }
  // Text fades out at the edges where there is more.
  const int edge = static_cast<int>(lh * 1.2f);
  for (int i = 0; i < edge; ++i) {
    const float a = 1 - static_cast<float>(i) / edge;
    if (scrolled > 1) c.rect({area_.x, view_.y + i, W, 1}, t_.bg.alpha(a));
    if (scrolled < limit - 1) c.rect({area_.x, view_.bottom() - 1 - i, W, 1}, t_.bg.alpha(a));
  }
  c.pop_clip();

  jump_at_ = {};
  if (!scroll_.follow && limit - scrolled > lh && view_.h > lh * 2) {
    const std::string s = approval_.empty() ? "↓ latest" : "↓ more to review";
    jump_ = col({axtui::text(s, approval_.empty() ? t_.fg : t_.amber)}).pad(ch * 1.2f, lh * 0.1f).fill(mix(t_.bg, t_.fg, 0.12f), lh);
    const float w = (text_cols(s) + 2.4f) * ch;
    const float h = layout(jump_, *font_, w);
    jump_at_ = {std::round(area_.x + (W - w) / 2), view_.bottom() - h, w, h};
    paint(jump_, p, jump_at_.x, jump_at_.y);
  }
}

double View::frame(Canvas& c, double now) {
  if (first_frame_ < 0) first_frame_ = now;
  const double dt = std::min(0.1, now - last_frame_);
  last_frame_ = now;
  std::vector<std::function<void(Screen&)>> posted;
  std::string batch;
  double next = -1;
  {
    std::lock_guard<std::mutex> g(mu_);
    posted.swap(posted_);
    if (!posted.empty()) next_text_frame_ = 0;
    if (!pending_text_.empty()) {
      if (now < next_text_frame_) next = next_text_frame_ - now;
      else {
        batch.swap(pending_text_);
        next_text_frame_ = now + 0.012;
      }
    }
  }
  TildeScreen shown(*this);
  for (auto& f : posted) f(shown);
  if (!batch.empty()) text(batch);
  queued_ = backend_.queued();
  update_ = backend_.update();
  auto soon = [&](double s) { next = next < 0 ? s : std::min(next, s); };

  // Terminals can change their palette while this screen is open. AXTUI consumes the
  // reply asynchronously; check it on the next frame without disturbing the editor.
  if (term_ && !opt_.background) {
    update_theme(term_->background());
    if (now >= next_theme_query_) {
      term_->write("\x1b]11;?\x1b\\");
      next_theme_query_ = now + 1;
    }
    soon(std::max(0.0, next_theme_query_ - now));
  }

  Paint p{c, *font_};
  const float ch = font_->advance(), lh = font_->line_height();
  const float H = static_cast<float>(size_.height());
  c.clear(t_.bg);
  place_panels();
  relayout();

  // Header.
  const float head_y = std::round(lh * 0.6f);
  const float mark_h = std::round(lh * 0.62f);
  Node mark = custom(std::ceil(mark_h * logo::kAspect), lh, [&](Paint& q, Rect r) {
    logo::draw(q.canvas, std::round(r.x), std::round(r.y + (r.h - mark_h) / 2), mark_h, blocks::brand(t_));
  });
  Node head = row({std::move(mark), axtui::text(visible(backend_.name()), t_.muted), spacer(),
                   axtui::text(visible(opt_.cwd), t_.faint).clip()});
  head.gap_ = ch * 2;
  layout(head, *font_, view_.w);
  // On the welcome screen the header sits below the artwork.

  // The prompt and everything attached to it.
  bottom_ = bottom(now);
  const float bottom_h = layout(bottom_, *font_, view_.w + ch * 2);
  bottom_y_ = std::round(H - bottom_h - lh * 0.5f);
  view_.y = head_y + lh * 1.7f;
  view_.h = std::max(0.f, bottom_y_ - lh * 0.6f - view_.y);

  if (show_approval_) {
    show_approval_ = false;
    scroll_.follow = true;
    // Start a long one at its first line, not its last.
    if (const Entry* e = tool(approval_); e && e->h > view_.h) {
      scroll_.follow = false;
      scroll_.y = scroll_.target = e->y;
    }
  }
  const bool welcome = entries_.empty() && view_.h > lh * 3;
  paint(head, p, view_.x, welcome ? view_.h + head_y : head_y);
  if (welcome) {
    const float hero = std::min(view_.h, std::round(view_.h * 0.5f + lh * 7));
    const bool landing = paint_hero(p, {area_.x, 0, area_.w, hero}, now);
    if (opt_.motion) soon(landing ? 0 : 1.0 / 12);
  }
  paint_conversation(p, dt);
  if (std::fabs(scroll_.target - scroll_.y) > 0.5) soon(0);
  paint(bottom_, p, view_.x - ch, bottom_y_);
  if (paint_panels(p, now)) soon(1 / 30.0);

  if (!approval_.empty() && approval_seen_ < 0) approval_seen_ = now;
  if (running_ && approval_.empty()) soon(opt_.motion ? 1 / 30.0 : 1);
  if (now < message_until_) soon(message_until_ - now + 0.01);
  if (now < quit_until_) soon(quit_until_ - now + 0.01);
  return next < 0 ? -1 : std::max(0.0, next);
}

}  // namespace ax::ui
