#include "axtui/widgets.hpp"

#include <algorithm>
#include <cmath>

#include "axtui/editor.hpp"
#include "axtui/text.hpp"

namespace axtui {

namespace {
bool plain_key(const Event& e, Key k) { return e.type == Event::Type::Key && e.key == k && !e.ctrl && !e.alt; }
bool activates(const Event& e) { return plain_key(e, Key::Enter) || (e.is(' ') && !e.ctrl && !e.alt); }

// The lowest and highest values, with some room between them.
std::pair<float, float> range(const std::vector<float>& values, const ChartOptions& o, bool from_zero) {
  float lo = INFINITY, hi = -INFINITY;
  for (float v : values)
    if (std::isfinite(v)) lo = std::min(lo, v), hi = std::max(hi, v);
  if (lo > hi) lo = 0, hi = 1;
  if (from_zero) lo = std::min(lo, 0.f), hi = std::max(hi, 0.f);
  lo = o.min.value_or(lo);
  hi = o.max.value_or(hi);
  if (!(hi - lo > 1e-9f)) hi = lo + std::max(1.f, std::fabs(lo) * 0.1f);
  return {lo, hi};
}
}  // namespace

// ---- controls ----

Node button(Ui& ui, const std::string& label, std::function<void()> on_click, bool primary, std::string id) {
  const Theme& t = ui.theme;
  id = "button:" + (id.empty() ? label : id);
  const bool focused = ui.focused(id);
  const Color text_color = primary ? rgb(0xffffff) : focused ? t.strong : t.fg;
  Node n = col({text(label, text_color, primary)})
               .hug()
               .pad(ui.ch * 1.5f, std::round(ui.lh * 0.2f))
               .fill(primary ? t.blue : t.fg.alpha(0.11f), ui.ch * 0.7f)
               .hover(t.strong.alpha(0.10f))
               .on_click(on_click)
               .on_key(id, [on_click](const Event& e) { return activates(e) && (on_click(), true); });
  if (focused) n.border_ = primary ? t.strong : t.blue;
  return n;
}

Node toggle(Ui& ui, const std::string& label, bool& on) {
  const Theme& t = ui.theme;
  const std::string id = "toggle:" + label;
  const float at = ui.animate(id, on ? 1.f : 0.f);
  const float h = std::round(ui.lh * 0.62f), w = std::round(h * 1.75f);
  const Color track = mix(t.line, t.blue, at), ring = ui.focused(id) ? t.blue : t.line;
  Node knob = custom(w, h, [=](Paint& p, Rect r) {
    p.canvas.rect(r, track, r.h / 2);
    p.canvas.border(r, ring, r.h / 2, std::max(1.f, std::round(r.h / 16)));
    const float radius = r.h * 0.36f;
    p.canvas.dot(r.x + r.h / 2 + (r.w - r.h) * at, r.y + r.h / 2, radius, rgb(0xffffff));
  });
  return row({std::move(knob), text(label, ui.focused(id) ? t.strong : t.fg)})
      .gap(ui.ch * 1.5f)
      .center()
      .on_click([&on] { on = !on; })
      .on_key(id, [&on](const Event& e) { return activates(e) && (on = !on, true); });
}

Node slider(Ui& ui, const std::string& name, float& value, float min, float max) {
  const Theme& t = ui.theme;
  const std::string id = "slider:" + name;
  if (!(max > min)) max = min + 1;
  if (!std::isfinite(value)) value = min;
  value = std::clamp(value, min, max);
  const float k = (value - min) / (max - min), ch = ui.ch;
  const bool focused = ui.focused(id);
  return custom(-1, ui.lh, [=](Paint& p, Rect r) {
           const float y = r.y + r.h / 2, radius = r.h * 0.2f, x = r.x + radius + (r.w - radius * 2) * k;
           p.canvas.line(r.x + radius, y, r.right() - radius, y, ch * 0.4f, t.fg.alpha(0.16f));
           p.canvas.line(r.x + radius, y, x, y, ch * 0.4f, t.blue);
           p.canvas.dot(x, y, radius, t.strong, focused ? 0.6f : 0);
         })
      .on_mouse(id, [&value, min, max](const Mouse& m) {
        const float edge = m.h * 0.2f;
        value = min + (max - min) * std::clamp((m.x - edge) / std::max(1.f, m.w - edge * 2), 0.f, 1.f);
      })
      .on_key(id, [&value, min, max](const Event& e) {
        const bool less = plain_key(e, Key::Left);
        if (!less && !plain_key(e, Key::Right)) return false;
        value = std::clamp(value + (less ? -1 : 1) * (max - min) / 20, min, max);
        return true;
      });
}

Node tabs(Ui& ui, const std::string& name, const std::vector<std::string>& labels, size_t& current) {
  const Theme& t = ui.theme;
  const std::string id = "tabs:" + name;
  const size_t n = labels.size();
  if (n) current = std::min(current, n - 1);
  std::vector<Node> out;
  for (size_t i = 0; i < n; ++i) {
    const bool on = i == current;
    Node tab = col({text(labels[i], on ? t.strong : t.muted, on)})
                   .hug()
                   .pad(ui.ch * 1.5f, std::round(ui.lh * 0.12f))
                   .hover(t.strong.alpha(0.06f), ui.ch * 0.6f)
                   .on_click([&current, i] { current = i; });
    if (on) tab.fill_ = ui.focused(id) ? mix(t.panel, t.blue, 0.35f) : mix(t.bg, t.fg, 0.11f);
    out.push_back(std::move(tab));
  }
  return row(std::move(out)).gap(ui.ch * 0.5f).on_key(id, [&current, n](const Event& e) {
    if (!n || (!plain_key(e, Key::Left) && !plain_key(e, Key::Right))) return false;
    current = (current + (e.key == Key::Left ? n - 1 : 1)) % n;
    return true;
  });
}

Node input(Ui& ui, const std::string& name, std::string& value, InputOptions o) {
  const Theme t = ui.theme;
  const std::string id = "input:" + name;
  Editor& ed = ui.state<Editor>(id);
  if (ed.text() != value) ed.set(value);
  const bool focused = ui.focused(id);
  Node field = custom(-1, ui.lh, [&ui, t, focused, value, cursor = ed.cursor(), hint = o.placeholder](Paint& p, Rect r) {
    const float adv = p.font.advance();
    const float before = text_cols(std::string_view(value).substr(0, std::min(cursor, value.size()))) * adv;
    const float caret_w = std::max(2.f, std::round(adv * 0.16f));
    const float shift = std::max(0.f, before + caret_w - r.w);  // keeps the cursor in view
    p.canvas.push_clip(r);
    if (value.empty()) p.font.draw(p.canvas, hint, r.x + adv * 0.5f, r.y, t.faint);
    p.font.draw(p.canvas, value, r.x - shift, r.y, t.fg);
    if (focused) {
      ui.caret_x = r.x + before - shift;
      ui.caret_y = r.y + r.h / 2;
      p.canvas.rect({ui.caret_x, r.y + r.h * 0.16f, caret_w, r.h * 0.68f}, t.blue, caret_w / 2);
    }
    p.canvas.pop_clip();
  });
  Node box = col({std::move(field)})
                 .pad(ui.ch, std::round(ui.lh * 0.25f))
                 .fill(t.fg.alpha(0.05f), ui.ch * 0.8f)
                 .on_key(id, [&ed, &value, submit = std::move(o.on_submit)](const Event& e) {
                   if (e.type == Event::Type::Key && e.key == Key::Enter) {
                     if (!submit) return false;
                     const std::string s = value;
                     ed.remember(s);
                     submit(s);
                     return true;
                   }
                   if (!ed.handle(e)) return false;
                   if (ed.text().find('\n') != std::string::npos) {  // pasted lines become one
                     const size_t from_end = ed.text().size() - ed.cursor();
                     std::string s = ed.text();
                     std::replace(s.begin(), s.end(), '\n', ' ');
                     ed.set(std::move(s), from_end);
                   }
                   value = ed.text();
                   return true;
                 });
  box.border_ = focused ? t.blue.alpha(0.8f) : t.fg.alpha(0.14f);
  return box;
}

namespace {
struct Area {
  Editor editor;
  int cols = 40, top = 0;  // from when it was last drawn
};

// Where each line starts and ends. Spaces at the end of a line stay on it.
std::vector<std::pair<size_t, size_t>> area_lines(const std::string& s, int cols) {
  cols = std::max(2, cols);
  std::vector<std::pair<size_t, size_t>> out;
  size_t start = 0, after_space = 0;
  int used = 0;
  for (size_t i = 0; i < s.size();) {
    const size_t at = i;
    const Cluster c = next_cluster(s, i);
    if (c.bytes == "\n") {
      out.push_back({start, at});
      start = after_space = i;
      used = 0;
      continue;
    }
    if (c.bytes != " " && used + c.cols > cols && at > start) {
      const size_t cut = after_space > start ? after_space : at;
      out.push_back({start, cut});
      start = after_space = cut;
      used = text_cols(std::string_view(s).substr(start, at - start));
    }
    used += c.cols;
    if (c.bytes == " ") after_space = i;
  }
  out.push_back({start, s.size()});
  return out;
}

int area_line(const std::vector<std::pair<size_t, size_t>>& lines, size_t cursor) {
  int at = 0;
  for (size_t i = 0; i < lines.size() && lines[i].first <= cursor; ++i) at = static_cast<int>(i);
  return at;
}

void area_move(Area& a, int line, int col) {
  const std::string s = a.editor.text();
  const auto lines = area_lines(s, a.cols);
  const size_t n = static_cast<size_t>(std::clamp(line, 0, static_cast<int>(lines.size()) - 1));
  size_t to = lines[n].first;
  while (to < lines[n].second) {
    size_t next = to;
    col -= next_cluster(s, next).cols;
    // The end of a wrapped line is the start of the next one.
    if (col < 0 || (next == lines[n].second && n + 1 < lines.size() && lines[n + 1].first == next)) break;
    to = next;
  }
  a.editor.set(s, s.size() - to);
}
}  // namespace

Node text_area(Ui& ui, const std::string& name, std::string& value, const std::string& placeholder) {
  const Theme t = ui.theme;
  const std::string id = "area:" + name;
  Area& a = ui.state<Area>(id);
  if (a.editor.text() != value) a.editor.set(value);
  const bool focused = ui.focused(id);
  const float pad_x = ui.ch, pad_y = std::round(ui.lh * 0.35f);
  Node field = custom(-1, -1, [&ui, &a, t, focused, placeholder](Paint& p, Rect r) {
    const float adv = p.font.advance(), lh = p.font.line_height();
    const std::string& s = a.editor.text();
    a.cols = std::max(2, static_cast<int>(r.w / adv) - 1);  // with room for the cursor
    const auto lines = area_lines(s, a.cols);
    const int count = static_cast<int>(lines.size()), rows = std::max(1, static_cast<int>(r.h / lh));
    const int at = area_line(lines, a.editor.cursor());
    a.top = std::clamp(a.top, std::max(0, at - rows + 1), at);
    a.top = std::min(a.top, std::max(0, count - rows));
    p.canvas.push_clip(r);
    if (s.empty()) p.font.draw(p.canvas, placeholder, r.x + adv * 0.5f, r.y, t.faint);
    for (int i = a.top; i < std::min(count, a.top + rows); ++i)
      p.font.draw(p.canvas, std::string_view(s).substr(lines[i].first, lines[i].second - lines[i].first), r.x, r.y + (i - a.top) * lh, t.fg);
    if (focused) {
      const size_t from = lines[at].first;
      const int col = std::min(a.cols, text_cols(std::string_view(s).substr(from, a.editor.cursor() - from)));
      const float w = std::max(2.f, std::round(adv * 0.16f)), y = r.y + (at - a.top) * lh;
      ui.caret_x = r.x + col * adv;
      ui.caret_y = y + lh / 2;
      p.canvas.rect({ui.caret_x, y + lh * 0.16f, w, lh * 0.68f}, t.blue, w / 2);
    }
    p.canvas.pop_clip();
  });
  Node box = col({std::move(field).grow()})
                 .pad(pad_x, pad_y)
                 .fill(t.fg.alpha(0.05f), ui.ch * 0.8f)
                 .grow()
                 .on_mouse(id, [&a, pad_x, pad_y, ch = ui.ch, lh = ui.lh](const Mouse& m) {
                   area_move(a, a.top + static_cast<int>(std::floor((m.y - pad_y) / lh)),
                             std::max(0, static_cast<int>(std::lround((m.x - pad_x) / ch))));
                 })
                 .on_key(id, [&a, &value](const Event& e) {
                   if (plain_key(e, Key::Up) || plain_key(e, Key::Down)) {
                     const auto lines = area_lines(a.editor.text(), a.cols);
                     const int at = area_line(lines, a.editor.cursor());
                     const size_t from = lines[at].first;
                     const int col = text_cols(std::string_view(a.editor.text()).substr(from, a.editor.cursor() - from));
                     area_move(a, at + (e.key == Key::Up ? -1 : 1), col);
                     return true;
                   }
                   Event use = e;
                   if (e.type == Event::Type::Key && e.key == Key::Enter) {
                     if (e.ctrl) return false;
                     use.shift = true;  // a new line
                   }
                   if (!a.editor.handle(use)) return false;
                   value = a.editor.text();
                   return true;
                 });
  box.border_ = focused ? t.blue.alpha(0.8f) : t.fg.alpha(0.14f);
  return box;
}

// ---- containers ----

Node panel(const Look& l, const std::string& title, Node child) {
  std::vector<Node> in;
  if (!title.empty()) {
    in.push_back(text(title, l.theme.muted).clip());
    in.push_back(space(std::round(l.lh * 0.4f)));
  }
  if (child.grow_ <= 0) child.grow_ = 1;
  in.push_back(std::move(child));
  return col(std::move(in)).pad(l.ch * 1.5f, std::round(l.lh * 0.6f)).fill(l.theme.panel, l.ch);
}

Node scroll_view(Ui& ui, const std::string& name, Node child) {
  const std::string id = "scroll:" + name;
  Scroll& s = ui.scroll(id);
  return scroll(s, std::move(child)).bar(ui.theme.faint).grow().on_key(id, [&s, lh = ui.lh](const Event& e) {
    if (plain_key(e, Key::Up)) s.by(-lh);
    else if (plain_key(e, Key::Down)) s.by(lh);
    else if (plain_key(e, Key::PageUp)) s.by(-s.view * 0.8);
    else if (plain_key(e, Key::PageDown)) s.by(s.view * 0.8);
    else if (plain_key(e, Key::Home)) s.to(0);
    else if (plain_key(e, Key::End)) s.to(s.limit());
    else return false;
    return true;
  });
}

Node modal(const Look& l, Node child) {
  Node box = col({std::move(child)}).hug().pad(l.ch * 2.5f, l.lh).fill(mix(l.theme.bg, l.theme.fg, 0.08f), l.ch * 1.2f);
  box.border_ = l.theme.line;
  return col({spacer(), std::move(box), spacer()}).align(Align::Center).fill(l.theme.bg.alpha(0.75f)).block();
}

Node key_hints(const Look& l, const std::vector<std::pair<std::string, std::string>>& keys) {
  std::vector<Span> out;
  for (const auto& [key, what] : keys) {
    if (!out.empty()) out.push_back({"   ", l.theme.faint, false});
    out.push_back({key, l.theme.muted, true});
    out.push_back({" " + what, l.theme.faint, false});
  }
  return rich(std::move(out));
}

// ---- lists ----

Node list(Ui& ui, const std::string& name, size_t count, size_t& selected,
          const std::function<Node(size_t, bool)>& make, ListOptions o) {
  const std::string id = "list:" + name;
  Scroll& s = ui.scroll(id);
  const double h = std::max(1.f, std::round(o.row_height > 0 ? o.row_height : ui.lh));
  if (count) selected = std::min(selected, count - 1);
  s.fit(s.view, count * h);
  const Theme& t = ui.theme;
  // It can't be taller than the window, so this is always enough rows.
  const size_t first = std::min(count, static_cast<size_t>(s.y / h));
  const size_t last = std::min(count, first + static_cast<size_t>(ui.height / h) + 2);
  std::vector<Node> rows;
  for (size_t i = first; i < last; ++i) {
    const bool on = i == selected;
    Node r = col({make(i, on)})
                 .pad(ui.ch, 0)
                 .height(static_cast<float>(h))
                 .hover(t.strong.alpha(0.05f), ui.ch * 0.5f)
                 .on_click([&selected, i, open = o.on_open] {
                   if (selected == i && open) open(i);
                   else selected = i;
                 });
    rows.push_back(std::move(r).fill(on ? (ui.focused(id) ? mix(t.bg, t.blue, 0.30f) : mix(t.bg, t.fg, 0.10f)) : t.bg.alpha(0),
                                     ui.ch * 0.5f));
  }
  Node n = scroll(s, col(std::move(rows))).bar(t.faint);
  n.content_ = count * h;
  n.content_y = first * h;
  return std::move(n).grow().on_key(id, [&s, &selected, count, h, open = std::move(o.on_open)](const Event& e) {
    if (!count) return false;
    const size_t page = std::max<size_t>(1, static_cast<size_t>(s.view / h));
    if (plain_key(e, Key::Up)) selected -= selected > 0;
    else if (plain_key(e, Key::Down)) selected = std::min(count - 1, selected + 1);
    else if (plain_key(e, Key::PageUp)) selected -= std::min(selected, page);
    else if (plain_key(e, Key::PageDown)) selected = std::min(count - 1, selected + page);
    else if (plain_key(e, Key::Home)) selected = 0;
    else if (plain_key(e, Key::End)) selected = count - 1;
    else if (plain_key(e, Key::Enter) && open) return open(selected), true;
    else return false;
    s.show(selected * h, (selected + 1) * h);
    return true;
  });
}

Node table(Ui& ui, const std::string& id, const std::vector<Column>& columns, size_t count, size_t& selected,
           const std::function<Cell(size_t, size_t)>& cell, TableOptions o) {
  const Theme& t = ui.theme;
  auto place = [&](Node n, const Column& c) {
    if (c.right) n.align_ = Align::End;
    n.one_line = true;
    if (c.width > 0) n.width_ = c.width * ui.ch;
    else n.grow_ = 1;
    return n;
  };
  std::vector<Node> head;
  for (size_t i = 0; i < columns.size(); ++i) {
    const bool sorted = static_cast<int>(i) == o.sorted;
    const std::string arrow = !sorted ? "" : o.descending ? " ↓" : " ↑";
    Node n = place(text(columns[i].title + arrow, sorted ? t.fg : t.faint), columns[i]);
    if (o.on_sort) n = std::move(std::move(n).hover(t.strong.alpha(0.06f), ui.ch * 0.4f)).on_click([f = o.on_sort, i] { f(i); });
    head.push_back(std::move(n));
  }
  const float gap = ui.ch * 2;
  Node body = list(ui, id, count, selected, [&](size_t r, bool on) {
    std::vector<Node> cells;
    for (size_t i = 0; i < columns.size(); ++i) {
      Cell c = cell(r, i);
      cells.push_back(place(text(std::move(c.text), c.color.value_or(on ? t.strong : t.fg), c.bold), columns[i]));
    }
    return row(std::move(cells)).gap(gap);
  }, {0, std::move(o.on_open)});
  return col({row(std::move(head)).gap(gap).pad(ui.ch, 0), space(std::round(ui.lh * 0.2f)), std::move(body)}).grow();
}

Node menu(const Look& l, const std::vector<MenuItem>& items, size_t& selected, size_t max_rows, float label_width,
          const std::string& empty) {
  const Theme& t = l.theme;
  const size_t n = items.size();
  std::vector<Node> rows;
  if (!n) rows.push_back(col({text(empty, t.muted)}).pad(l.ch, 0));
  selected = n ? std::min(selected, n - 1) : 0;
  max_rows = std::max<size_t>(1, max_rows);
  const size_t first = selected >= max_rows ? selected - max_rows + 1 : 0;
  for (size_t i = first; i < std::min(n, first + max_rows); ++i) {
    const bool on = i == selected;
    Node r = row({text(on ? "›" : " ", t.blue, true).width(l.ch * 2),
                  text(items[i].label, on ? t.strong : t.muted, on).clip().width(label_width),
                  text(items[i].detail, t.faint).clip().grow(), text(items[i].note, t.blue)});
    // Give every row the same shape, so nothing moves with the selection.
    Node box = col({std::move(r)}).pad(l.ch, l.lh * 0.08f).id("item:" + std::to_string(i));
    rows.push_back(std::move(box).fill(on ? t.panel : t.bg, l.ch * 0.6f));
  }
  return col(std::move(rows));
}

// ---- charts ----

Node line_chart(const Look& l, std::vector<float> values, ChartOptions o) {
  const Color color = o.color.value_or(l.theme.blue);
  return custom(-1, o.height, [color, o, values = std::move(values)](Paint& p, Rect r) {
    if (values.empty() || r.w < 2 || r.h < 2) return;
    const auto [lo, hi] = range(values, o, false);
    const float thick = std::max(1.5f, p.font.advance() * 0.14f), top = r.y + thick, tall = r.h - thick * 2;
    // With more values than pixels, draw the lowest and highest in each one, so peaks still show.
    const size_t n = values.size(), step = std::max<size_t>(1, n / static_cast<size_t>(r.w));
    std::vector<std::pair<float, float>> run;
    auto flush = [&] {
      p.canvas.area(run, r.bottom(), color.alpha(0.30f), color.alpha(0));
      for (size_t i = 1; i < run.size(); ++i) p.canvas.line(run[i - 1].first, run[i - 1].second, run[i].first, run[i].second, thick, color);
      if (run.size() == 1) p.canvas.dot(run[0].first, run[0].second, thick, color);
      run.clear();
    };
    p.canvas.push_clip(r);
    auto add = [&](size_t i) {
      const float x = r.x + thick + (n > 1 ? (r.w - thick * 2) * static_cast<float>(i) / static_cast<float>(n - 1) : 0);
      run.emplace_back(x, top + tall * (1 - std::clamp((values[i] - lo) / (hi - lo), 0.f, 1.f)));
    };
    for (size_t i = 0; i < n; i += step) {
      size_t low = i, high = i;
      bool gap = false;
      for (size_t k = i; k < std::min(n, i + step); ++k) {
        gap = gap || !std::isfinite(values[k]);
        if (values[k] < values[low]) low = k;
        if (values[k] > values[high]) high = k;
      }
      if (gap) {
        flush();
        continue;
      }
      add(std::min(low, high));
      if (low != high) add(std::max(low, high));
    }
    const bool ends = !run.empty() && std::isfinite(values.back());
    const std::pair<float, float> end = ends ? run.back() : std::pair<float, float>{};
    flush();
    if (ends) p.canvas.dot(end.first, end.second, thick * 1.4f, color, 0.5f);
    p.canvas.pop_clip();
  });
}

Node bar_chart(const Look& l, std::vector<float> values, ChartOptions o) {
  const Color color = o.color.value_or(l.theme.blue);
  return custom(-1, o.height, [color, o, values = std::move(values)](Paint& p, Rect r) {
    if (values.empty() || r.w < 1 || r.h < 1) return;
    const auto [lo, hi] = range(values, o, true);
    const float low = lo, high = hi;
    const float step = r.w / static_cast<float>(values.size()), gap = step > 4 ? std::max(1.f, step * 0.2f) : 0;
    auto y = [&](float v) { return r.y + r.h * (1 - std::clamp((v - low) / (high - low), 0.f, 1.f)); };
    const float zero = y(0);
    for (size_t i = 0; i < values.size(); ++i) {
      if (!std::isfinite(values[i])) continue;
      const float at = y(values[i]), w = step - gap;
      p.canvas.gradient({r.x + step * static_cast<float>(i) + gap / 2, std::min(at, zero), w, std::fabs(at - zero)}, color,
                        color.alpha(0.55f), std::min(w * 0.25f, 6.f));
    }
  });
}

Node dot_chart(const Look& l, std::vector<float> values, int rows, ChartOptions o) {
  const Theme t = l.theme;
  const Color color = o.color.value_or(t.blue);
  rows = std::clamp(rows, 1, 200);
  return custom(-1, o.height, [=, values = std::move(values)](Paint& p, Rect r) {
    const float step = std::floor(r.h / static_cast<float>(rows));
    if (step < 2) return;
    const auto [lo, hi] = range(values, o, true);
    const int cols = static_cast<int>(r.w / step);
    const float left = r.right() - static_cast<float>(cols) * step, top = r.bottom() - static_cast<float>(rows) * step;
    for (int x = 0; x < cols; ++x) {
      const long at = static_cast<long>(values.size()) - cols + x;
      const float v = at >= 0 ? values[static_cast<size_t>(at)] : NAN;
      const float level = std::isfinite(v) ? std::clamp((v - lo) / (hi - lo), 0.f, 1.f) * static_cast<float>(rows) : 0;
      const int lit = level > 0 ? std::max(1, static_cast<int>(std::lround(level))) : 0;
      for (int y = 0; y < rows; ++y) {
        const bool on = y < lit, tip = y + 1 == lit;
        const Color c = tip ? mix(color, t.strong, 0.75f) : on ? mix(mix(t.bg, color, 0.45f), color, static_cast<float>(y) / static_cast<float>(rows)) : t.line;
        p.canvas.dot(left + (static_cast<float>(x) + 0.5f) * step, top + (static_cast<float>(rows - y) - 0.5f) * step,
                     step * (on ? 0.30f : 0.18f), c, tip ? 0.5f : 0);
      }
    }
  });
}

Node ring_chart(const Look& l, float value, const std::string& label, float size, std::optional<Color> color) {
  const Theme t = l.theme;
  const Color c = color.value_or(t.blue);
  value = std::isfinite(value) ? std::clamp(value, 0.f, 1.f) : 0;
  return custom(size, size, [=](Paint& p, Rect r) {
    const float thick = size * 0.09f, radius = size / 2 - thick, cx = r.x + r.w / 2, cy = r.y + r.h / 2;
    p.canvas.ring(cx, cy, radius, thick, 0, 1, t.line);
    if (value > 0) p.canvas.ring(cx, cy, radius, thick, 0, value, c);
    p.font.draw(p.canvas, label, std::round(cx - static_cast<float>(text_cols(label)) * p.font.advance() / 2),
                std::round(cy - p.font.line_height() / 2), t.strong, true);
  });
}

// ---- dots ----

Node dot_matrix(int columns, int rows, const std::function<Color(int, int)>& color, float glow, float width, float height) {
  columns = std::clamp(columns, 1, 2000);
  rows = std::clamp(rows, 1, 2000);
  // Ask for the colours now: what the function refers to may be gone when this is drawn.
  std::vector<Color> colors;
  colors.reserve(static_cast<size_t>(columns) * rows);
  for (int y = 0; y < rows; ++y)
    for (int x = 0; x < columns; ++x) colors.push_back(color(x, y));
  return custom(width, height, [columns, rows, glow, colors = std::move(colors)](Paint& p, Rect r) {
    float step = std::min(r.w / static_cast<float>(columns), r.h / static_cast<float>(rows));
    if (step >= 4) step = std::floor(step);  // whole pixels, so every dot looks the same
    const float left = std::floor(r.x + (r.w - step * static_cast<float>(columns)) / 2);
    const float top = std::floor(r.y + (r.h - step * static_cast<float>(rows)) / 2);
    for (int y = 0; y < rows; ++y)
      for (int x = 0; x < columns; ++x)
        p.canvas.dot(left + (static_cast<float>(x) + 0.5f) * step, top + (static_cast<float>(y) + 0.5f) * step, step * 0.32f,
                     colors[static_cast<size_t>(y) * columns + x], glow);
  });
}

Node dot_meter(const Look& l, float value, int dots, std::optional<Color> color) {
  const Theme t = l.theme;
  const Color on = color.value_or(t.blue);
  dots = std::clamp(dots, 1, 500);
  return custom(l.ch * static_cast<float>(dots) * 0.625f, l.lh, [=](Paint& p, Rect r) {
    draw_dot_meter(p.canvas, r, value, dots, on, mix(on, t.strong, 0.7f), t.line);
  });
}

Node dot_spinner(Ui& ui) {
  ui.next_frame(ui.motion ? 1 / 30.0 : 1);
  const Theme t = ui.theme;
  const float time = ui.motion ? static_cast<float>(ui.now) : 0.6f;
  return custom(ui.ch * 8, std::round(ui.ch * 1.9f),
                [t, time](Paint& p, Rect r) { draw_dot_wave(p.canvas, r, 3, time, t.bg, t.blue, t.strong); });
}

float noise(int a, int b) {
  uint32_t h = static_cast<uint32_t>(a) * 0x9E3779B1u ^ static_cast<uint32_t>(b) * 0x85EBCA77u;
  h ^= h >> 15;
  h *= 0xC2B2AE3Du;
  h ^= h >> 13;
  return static_cast<float>(h & 0xFFFFFF) / 0x1000000;
}

void draw_dot_meter(Canvas& c, Rect r, float value, int n, Color on, Color tip, Color off) {
  const float step = r.w / n, full = std::isfinite(value) ? std::clamp(value, 0.f, 1.f) : 0;
  const int lit = full > 0 ? std::max(1, static_cast<int>(std::lround(full * n))) : 0;
  for (int i = 0; i < n; ++i)
    c.dot(r.x + (i + 0.5f) * step, r.y + r.h / 2, step * 0.24f, i + 1 == lit ? tip : i < lit ? on : off, i < lit ? 0.35f : 0);
}

void draw_dot_wave(Canvas& canvas, Rect r, int rows, float time, Color bg, Color color, Color spark) {
  const float step = r.h / rows;
  const int cols = static_cast<int>(r.w / step);
  for (int y = 0; y < rows; ++y)
    for (int x = 0; x < cols; ++x) {
      const float wave = 0.5f + 0.5f * std::sin(x * 0.75f - time * 6 + y * 0.9f);
      const float n = noise(x + static_cast<int>(time * 7), y);
      const float v = wave * wave;
      Color c = mix(mix(bg, color, 0.22f), color, v);
      if (n > 0.93f) c = mix(c, spark, 0.85f);
      canvas.dot(r.x + (x + 0.5f) * step, r.y + (y + 0.5f) * step, step * 0.25f, c, v * 0.45f);
    }
}

}  // namespace axtui
