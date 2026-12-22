// The view's state, and what the user does to it. Drawing is in view_paint.cpp.
#include "ui/view.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

#include "axtui/text.hpp"
#include "display_path.hpp"
#include "ui/blocks.hpp"
#include "ui/changes.hpp"
#include "ui/prompt_layout.hpp"
#include "ui/sidebar.hpp"

using namespace axtui;

namespace ax::ui {

namespace {
constexpr double kAnswerDelay = 0.5;  // seconds before a question takes keys, so typing ahead can't answer it

bool blank(const std::string& s) { return s.find_first_not_of(" \n\t") == std::string::npos; }

std::string lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// What only the view does.
const std::vector<Command>& own_commands() {
  static const std::vector<Command> c = {{"/help", "show the keys"}, {"/exit", "quit"}};
  return c;
}
}  // namespace

View::View(Backend& backend, Options options) : backend_(backend), opt_(std::move(options)) {
  scroll_.sticky = true;
  const PanelContext ctx{backend_, t_, font_};
  panels_.push_back(std::make_unique<Sidebar>(ctx));
  panels_.push_back(std::make_unique<ChangesPanel>(ctx));
  resize(size_, std::nullopt);
}

void View::resized(const TermSize& size, Terminal& term) {
  term_ = &term;
  resize(size, term.background());
}

void View::resize(const TermSize& size, std::optional<Color> background) {
  if (!font_ || size.cell_w != size_.cell_w) font_ = std::make_unique<Font>(opt_.font, static_cast<float>(size.cell_w));
  size_ = size;
  update_theme(background);
  select_ = {};
  for (Entry& e : entries_) e.stale = true;
  place_panels();
}

void View::update_theme(std::optional<Color> background) {
  const Color bg = opt_.background.value_or(background.value_or(rgb(0x0b0b0b)));
  if (theme_ready_ && t_.bg.r == bg.r && t_.bg.g == bg.g && t_.bg.b == bg.b) return;
  t_ = Theme::for_background(bg);
  blocks::tint(t_);
  theme_ready_ = true;
  for (Entry& e : entries_) e.stale = true;
}

void View::post_text(std::string_view delta) {
  if (delta.empty()) return;
  bool first;
  {
    std::lock_guard<std::mutex> g(mu_);
    first = pending_text_.empty();
    pending_text_.append(delta);
  }
  if (first) wake();
}

void View::post(std::function<void(Screen&)> f) {
  {
    std::lock_guard<std::mutex> g(mu_);
    // A non-text event is a barrier, including discard, tool start and end of turn.
    if (!pending_text_.empty()) {
      posted_.push_back([t = std::move(pending_text_)](Screen& s) { s.text(t); });
      pending_text_.clear();
    }
    posted_.push_back(std::move(f));
  }
  wake();
}

void View::choose(Choices choices) {
  if (choices.items.empty()) return;
  choices.selected = std::min(choices.selected, choices.items.size() - 1);
  choices_ = std::move(choices);
  menu_closed_ = true;
  scroll_.follow = true;
}

void View::pick(size_t index) {
  if (!choices_ || index >= choices_->items.size()) return;
  const std::string command = choices_->items[index].command;
  choices_.reset();
  picked_from_list_ = true;
  backend_.submit(command);
}

void View::close_picker() {
  choices_.reset();
  // A command that only opened the picker leaves nothing behind.
  if (!entries_.empty() && entries_.back().kind == Entry::Kind::Command && entries_.back().pieces.empty()) entries_.pop_back();
}

// ---- what the backend reports ----

View::Entry& View::add(Entry::Kind kind) {
  Entry e;
  e.kind = kind;
  entries_.push_back(std::move(e));
  return entries_.back();
}

View::Entry* View::tool(const std::string& id) {
  for (auto e = entries_.rbegin(); e != entries_.rend(); ++e)
    if (std::find(e->ids.begin(), e->ids.end(), id) != e->ids.end()) return &*e;
  return nullptr;
}

void View::say(const std::string& s, Tone tone) { note({{s, tone}}); }

void View::user(const std::string& s) {
  add(Entry::Kind::User).text = s;
  scroll_.follow = true;
}

void View::command_start(const std::string& s) {
  scroll_.follow = true;
  if (std::exchange(picked_from_list_, false) && !entries_.empty() && entries_.back().kind == Entry::Kind::Command) {
    entries_.back().pieces.clear();  // the choice replaces what opening the list said
    entries_.back().stale = true;
    return;
  }
  add(Entry::Kind::Command).text = s;
}

void View::command_output(const std::vector<Styled>& pieces) {
  if (entries_.empty() || entries_.back().kind != Entry::Kind::Command) return note(pieces);
  Entry& e = entries_.back();
  for (const Styled& p : pieces)
    if (!e.pieces.empty() && e.pieces.back().tone == p.tone) e.pieces.back().text += p.text;
    else e.pieces.push_back(p);
  while (!e.pieces.empty() && blank(e.pieces.back().text)) e.pieces.pop_back();
  if (!e.pieces.empty())
    while (!e.pieces.back().text.empty() && e.pieces.back().text.back() == '\n') e.pieces.back().text.pop_back();
  e.stale = true;
  scroll_.follow = true;
}

void View::turn_start() {
  running_ = true;
  started_ = last_frame_;
}

void View::text(const std::string& delta) {
  if (entries_.empty() || entries_.back().kind != Entry::Kind::Reply) add(Entry::Kind::Reply);
  // Over the whole reply, as a path may be split between deltas.
  entries_.back().text = tilde_home(entries_.back().text + delta);
  entries_.back().stale = true;
}

void View::reply(const std::string& s) {
  add(Entry::Kind::Reply).text = s;
  scroll_.follow = true;
}

void View::discard_reply() {
  if (!entries_.empty() && entries_.back().kind == Entry::Kind::Reply) entries_.pop_back();
}

void View::tool_start(const ToolCall& call) {
  if (!entries_.empty() && call.verb == "read") {
    Entry& last = entries_.back();
    if (last.kind == Entry::Kind::Tool && last.call.verb == "read" && !last.result.failed && !last.pending) {
      last.call.target += ", " + call.target;
      last.ids.push_back(call.id);
      ++last.open;
      last.stale = true;
      return;
    }
  }
  Entry& e = add(Entry::Kind::Tool);
  e.call = call;
  e.ids = {call.id};
  e.open = 1;
}

void View::tool_end(const std::string& id, const ToolDone& r) {
  Entry* e = tool(id);
  if (!e || e->open == 0) return;
  --e->open;
  e->pending = false;
  e->result.failed = e->result.failed || r.failed;
  e->result.seconds += r.seconds;
  if (!r.output.empty()) e->result.output += (e->result.output.empty() ? "" : "\n") + r.output;
  e->stale = true;
}

void View::note(const std::vector<Styled>& pieces) {
  // Output that arrives in parts, such as a list, is one note.
  Entry& e = add(Entry::Kind::Note);
  e.pieces = pieces;
  while (!e.pieces.empty() && blank(e.pieces.back().text)) e.pieces.pop_back();
  if (!e.pieces.empty()) {
    std::string& last = e.pieces.back().text;
    while (!last.empty() && last.back() == '\n') last.pop_back();
  }
  if (e.pieces.empty()) entries_.pop_back();
  scroll_.follow = true;
}

void View::context(long used, long size) { used_ = used, window_ = size; }

void View::turn_end(const std::string& why) {
  running_ = false;
  if (!approval_.empty()) {
    approval_.clear();
    editor_.set(draft_);
    prompt_anchor_ = prompt_end_ = editor_.cursor();
    draft_.clear();
  }
  for (Entry& e : entries_) {
    if (e.kind != Entry::Kind::Tool || (!e.open && !e.pending)) continue;
    if (e.open) e.result.failed = true, e.result.output = why.empty() ? "no result" : why;
    e.open = 0;
    e.pending = false;
    e.stale = true;
  }
  if (!why.empty()) say(why, Tone::Warn);
}

void View::draft(const std::string& s) {
  if (blank(s)) return;
  editor_.set(s + (editor_.empty() ? "" : "\n" + editor_.text()));
  prompt_anchor_ = prompt_end_ = editor_.cursor();
}

void View::cleared() {
  entries_.clear();
  select_ = {};
  used_ = 0;
}

std::string View::transcript() {
  relayout();
  Selection all{0, 0, 1e6f, content_h_ + 1, true};
  std::vector<Piece> out;
  for (const Entry& e : entries_) selected(e.node, *font_, 0, e.y, all, out);
  return join(std::move(out));
}

void View::toggle(size_t i) {
  if (i >= entries_.size()) return;
  entries_[i].expanded = !entries_[i].expanded;
  entries_[i].stale = true;
  scroll_.follow = false;
  select_ = {};
}

// ---- input ----

std::optional<View::Menu> View::menu() const {
  const std::string& s = editor_.text();
  if (menu_closed_ || !approval_.empty() || s.empty()) return {};
  if (s[0] != '/' || s.find_first_of(" \n") != std::string::npos) return mentions();
  Menu m;
  const std::string q = lower(s);
  auto consider = [&](const Command& c) {
    if (lower(c.name).rfind(q, 0) == 0) m.items.push_back({c.name.substr(1), c.about});
  };
  for (const Command& c : backend_.commands()) consider(c);
  for (const Command& c : own_commands()) consider(c);
  for (const auto& p : panels_) consider({p->command(), "show or hide " + p->title() + " (ctrl-" + p->shortcut() + ")"});
  m.empty = "no such command";
  return m;
}

std::optional<View::Menu> View::mentions() const {
  Menu m;
  m.at = partial_mention(editor_.text(), editor_.cursor());
  if (!m.at.found()) return {};
  m.files = true;
  const auto files = backend_.files();
  if (!files) {
    m.empty = "looking for files…";
    return m;
  }
  if (files != ranked_files_ || m.at.query != ranked_query_) {
    ranked_ = rank_paths(*files, m.at.query, 50);
    ranked_files_ = files;
    ranked_query_ = m.at.query;
  }
  for (const std::string& path : ranked_) m.items.push_back({path, ""});
  m.empty = files->empty() ? "no files here" : "no matching files";
  return m;
}

void View::complete(const Menu& m) {
  if (m.items.empty()) return;
  const std::string id = m.items[std::min(picked_, m.items.size() - 1)].id;
  picked_ = 0;
  if (!m.files) return editor_.set("/" + id + " ");
  // A folder stays open, so what's in it can be chosen next.
  const std::string& s = editor_.text();
  const std::string after = s.substr(m.at.end);
  const bool space = id.back() != '/' && (after.empty() || after[0] != ' ');
  editor_.set(s.substr(0, m.at.at) + mention_text(id) + (space ? " " : "") + after, after.size());
}

bool View::command(const std::string& s) {
  if (s == "/exit" || s == "/quit") {
    quit_ = true;
  } else if (Panel* p = panel(s)) {
    toggle_panel(*p);
  } else if (s == "/update") {
    start_update();
  } else if (s == "/help") {
    say("enter   send                shift-enter, ctrl-j  new line\n"
        "↑ ↓     earlier prompts     page up, page down   scroll\n"
        "drag    copy text           click a tool call    show or hide its output\n"
        "ctrl-o  the latest output   esc, ctrl-c          stop          ctrl-d  quit\n"
        "ctrl-b  conversations       ctrl-g               git changes   tab     next panel\n"
        "@path   send a file or folder with the message (type @ to choose one)\n"
        "while it works, enter queues a message for the model, and ↑ takes queued ones back");
  } else {
    return false;
  }
  return true;
}

void View::enter(double) {
  if (!approval_.empty()) return choose_option(approval_pick_);
  if (choices_) return pick(choices_->selected);
  if (auto m = menu(); m && !m->items.empty()) {
    if (m->files) return complete(*m);  // enter chooses a path; the next one sends
    editor_.set("/" + m->items[std::min(picked_, m->items.size() - 1)].id);
    picked_ = 0;
  }
  if (blank(editor_.text())) return;
  std::string s = editor_.take();
  prompt_anchor_ = prompt_end_ = 0;
  menu_closed_ = false;
  if (s[0] == '/') {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\n')) s.pop_back();
    if (command(s)) return;
    const std::string word = s.substr(0, s.find_first_of(" \n"));
    bool known = false;
    for (const Command& c : backend_.commands()) known = known || c.name == word;
    // A path such as /usr/bin is a message, not a command.
    if (!known && word.find('/', 1) == std::string::npos) return say("there's no command called " + word, Tone::Warn);
  }
  scroll_.follow = true;
  backend_.submit(s);
}

size_t View::prompt_position(float x, float y) const {
  PromptLayout wrapped(editor_.text(), prompt_cols_);
  const int row = static_cast<int>(std::floor((y - prompt_rect_.y) / font_->line_height()));
  const int line = prompt_top_ + std::clamp(row, 0, std::max(0, std::min(8, prompt_count_ - prompt_top_) - 1));
  const int col = std::max(0, static_cast<int>(std::round((x - prompt_rect_.x) / font_->advance())));
  return wrapped.at(editor_.text(), line, col);
}

void View::erase_prompt_selection() {
  const size_t lo = std::min({prompt_anchor_, prompt_end_, editor_.text().size()}), hi = std::min(std::max(prompt_anchor_, prompt_end_), editor_.text().size());
  if (lo == hi) return;
  std::string text = editor_.text();
  text.erase(lo, hi - lo);
  editor_.set(text, text.size() - lo);
  prompt_anchor_ = prompt_end_ = lo;
}

void View::copy_prompt_selection(double now) {
  const size_t lo = std::min({prompt_anchor_, prompt_end_, editor_.text().size()}), hi = std::min(std::max(prompt_anchor_, prompt_end_), editor_.text().size());
  if (lo == hi) return;
  copied_ = editor_.text().substr(lo, hi - lo);
  if (term_) term_->copy(copied_);
  message_ = "copied";
  message_until_ = now + 1.5;
}

void View::key(const Event& e, double now) {
  if (choices_ && approval_.empty()) {
    const size_t n = choices_->items.size();
    size_t& at = choices_->selected;
    if (e.is_ctrl('c') || e.key == Key::Escape) close_picker();
    else if (e.key == Key::Up || e.is_ctrl('p')) at = (at + n - 1) % n;
    else if (e.key == Key::Down || e.is_ctrl('n') || e.key == Key::Tab) at = (at + 1) % n;
    else if (e.key == Key::PageUp) at = at > 8 ? at - 8 : 0;
    else if (e.key == Key::PageDown) at = std::min(n - 1, at + 8);
    else if (e.key == Key::Home) at = 0;
    else if (e.key == Key::End) at = n - 1;
    else if (e.key == Key::Enter && !e.shift && !e.alt) enter(now);
    else if (e.key == Key::Char && e.text.size() == 1 && e.text[0] >= '1' && e.text[0] <= '9' && static_cast<size_t>(e.text[0] - '1') < n)
      pick(static_cast<size_t>(e.text[0] - '1'));  // as in Claude Code: a number chooses at once
    return;
  }
  if (!approval_.empty() && approval_key(e)) return;
  if (panel_key(e)) return;
  const bool ctrl_c = e.is_ctrl('c');
  if (!ctrl_c) quit_until_ = -1;
  auto m = menu();
  if (ctrl_c && prompt_anchor_ != prompt_end_) {
    copy_prompt_selection(now);
  } else if (ctrl_c) {
    if (running_) backend_.cancel();
    else if (!editor_.empty()) editor_.set(""), prompt_anchor_ = prompt_end_ = 0;
    else if (now < quit_until_) quit_ = true;
    else quit_until_ = now + 2;
  } else if (e.is_ctrl('d') && editor_.empty()) {
    quit_ = true;
  } else if (e.is_ctrl('o')) {
    for (size_t i = entries_.size(); i-- > 0;)
      if (Entry& x = entries_[i]; x.kind == Entry::Kind::Tool && !x.open && !x.pending &&
                                  (!x.result.output.empty() || !x.call.diff.empty()))
        return toggle(i);
  } else if (e.key == Key::Escape) {
    if (m) menu_closed_ = true;
    else if (running_) backend_.cancel();
  } else if (e.key == Key::PageUp || e.key == Key::PageDown) {
    scroll_.by((e.key == Key::PageUp ? -1 : 1) * view_.h * 0.8f);
  } else if (m && (e.key == Key::Up || e.key == Key::Down)) {
    const size_t n = std::max<size_t>(1, m->items.size());
    picked_ = (std::min(picked_, n - 1) + (e.key == Key::Up ? n - 1 : 1)) % n;
  } else if (m && e.key == Key::Tab) {
    complete(*m);
  } else if (e.key == Key::Enter && !e.shift && !e.alt) {
    prompt_anchor_ = prompt_end_ = editor_.cursor();
    enter(now);
  } else if (!approval_.empty() && (e.key == Key::Up || e.key == Key::Down)) {
    scroll_.by((e.key == Key::Up ? -1 : 1) * font_->line_height());  // an earlier prompt isn't an answer
  } else if (e.key == Key::Up && editor_.empty() && !queued_.empty()) {
    std::string back;
    for (const std::string& q : backend_.take_back()) back += (back.empty() ? "" : "\n") + q;
    queued_.clear();
    editor_.set(back);
    prompt_anchor_ = prompt_end_ = editor_.cursor();
  } else {
    const std::string before = editor_.text();
    const bool navigation = e.key == Key::Left || e.key == Key::Right || e.key == Key::Home || e.key == Key::End ||
                            e.key == Key::Up || e.key == Key::Down;
    const bool extend = navigation && e.shift;
    if (extend && prompt_anchor_ == prompt_end_) prompt_anchor_ = editor_.cursor();
    if (!extend && prompt_anchor_ != prompt_end_) {
      if (e.key == Key::Backspace || e.key == Key::Delete || (e.key == Key::Char && !e.ctrl && !e.alt) ||
          (e.key == Key::Enter && (e.shift || e.alt))) {
        erase_prompt_selection();
        if (e.key == Key::Backspace || e.key == Key::Delete) return;
      } else prompt_anchor_ = prompt_end_ = editor_.cursor();
    }
    editor_.handle(e);
    if (extend) prompt_end_ = editor_.cursor();
    else prompt_anchor_ = prompt_end_ = editor_.cursor();
    prompt_follow_ = true;
    if (editor_.text() != before) menu_closed_ = false, picked_ = 0;
  }
}

void View::mouse(const Event& e, double now) {
  mouse_x_ = e.x;
  mouse_y_ = e.y;
  if (!dragging_ && !prompt_dragging_ && panel_mouse(e)) return;
  const float lh = font_->line_height();
  const float cx = e.x - view_.x, cy = e.y - view_.y - offset_ + static_cast<float>(scroll_.y);
  if ((e.mouse == Event::Mouse::WheelUp || e.mouse == Event::Mouse::WheelDown) && prompt_rect_.contains(e.x, e.y)) {
    prompt_top_ = std::clamp(prompt_top_ + (e.mouse == Event::Mouse::WheelUp ? -3 : 3), 0, std::max(0, prompt_count_ - 8));
    prompt_follow_ = false;
  } else if (e.mouse == Event::Mouse::Press && e.button == 0 && prompt_rect_.contains(e.x, e.y)) {
    const size_t pos = prompt_position(e.x, e.y);
    editor_.set(editor_.text(), editor_.text().size() - pos);
    prompt_anchor_ = prompt_end_ = pos;
    prompt_dragging_ = true;
    select_ = {};
    prompt_follow_ = true;
  } else if ((e.mouse == Event::Mouse::Drag || e.mouse == Event::Mouse::Release) && prompt_dragging_) {
    if (e.mouse == Event::Mouse::Drag && e.y < prompt_rect_.y) prompt_top_ = std::max(0, prompt_top_ - 1);
    if (e.mouse == Event::Mouse::Drag && e.y >= prompt_rect_.bottom()) prompt_top_ = std::min(std::max(0, prompt_count_ - 8), prompt_top_ + 1);
    prompt_end_ = prompt_position(e.x, e.y);
    editor_.set(editor_.text(), editor_.text().size() - prompt_end_);
    prompt_follow_ = false;
    if (e.mouse == Event::Mouse::Release) {
      prompt_dragging_ = false;
      copy_prompt_selection(now);
    }
  } else if (e.mouse == Event::Mouse::WheelUp || e.mouse == Event::Mouse::WheelDown) {
    scroll_.by((e.mouse == Event::Mouse::WheelUp ? -1 : 1) * lh * 1.5f);
  } else if (e.mouse == Event::Mouse::Press && e.button == 0) {
    select_ = {};
    if (jump_at_.contains(e.x, e.y)) {
      scroll_.follow = true;
    } else if (e.y >= view_.y && e.y < view_.bottom()) {  // or beside it, in the margins
      select_ = {cx, cy, cx, cy, true};
      dragging_ = true;
    } else if (const std::string* id = hit(bottom_, cx + font_->advance(), e.y - bottom_y_); id && !approval_.empty() &&
                                                                                           id->rfind("approve:", 0) == 0) {
      choose_option(static_cast<size_t>(std::stoul(id->substr(8))));
    } else if (const std::string* id = hit(bottom_, cx + font_->advance(), e.y - bottom_y_); id && update_click(*id)) {
      return;
    } else if (const std::string* id = hit(bottom_, cx + font_->advance(), e.y - bottom_y_); id && id->rfind("item:", 0) == 0) {
      if (choices_) return pick(static_cast<size_t>(std::stoul(id->substr(5))));
      picked_ = static_cast<size_t>(std::stoul(id->substr(5)));
      enter(now);
    }
  } else if (e.mouse == Event::Mouse::Drag && dragging_) {
    if (e.y < view_.y) scroll_.by(-lh), scroll_.follow = false;
    else if (e.y > view_.bottom()) scroll_.by(lh);
    select_.x1 = cx;
    select_.y1 = cy;
  } else if (e.mouse == Event::Mouse::Release && dragging_) {
    dragging_ = false;
    if (std::hypot(select_.x1 - select_.x0, select_.y1 - select_.y0) < font_->advance() / 2) {
      select_ = {};
      for (size_t i = 0; i < entries_.size(); ++i)
        if (const std::string* id = hit(entries_[i].node, cx, cy - entries_[i].y); id && id->rfind("tool:", 0) == 0)
          return toggle(i);
      return;
    }
    std::vector<Piece> out;
    for (const Entry& x : entries_) selected(x.node, *font_, 0, x.y, select_, out);
    copied_ = join(std::move(out));
    if (blank(copied_)) return;
    if (term_) term_->copy(copied_);
    message_ = "copied";
    message_until_ = now + 1.5;
  }
}

void View::event(const Event& e, double now) {
  // Keys already on their way when a question appears aren't an answer to it.
  const bool stopping = e.is_ctrl('c') || (e.type == Event::Type::Key && e.key == Key::Escape);
  if (!approval_.empty() && e.type != Event::Type::Mouse && !stopping &&
      (approval_seen_ < 0 || now < approval_seen_ + kAnswerDelay))
    return;
  if (e.type == Event::Type::Mouse) mouse(e, now);
  else if (e.type == Event::Type::Key) key(e, now);
  else if (e.type == Event::Type::Paste) {
    if (!approval_.empty() && !telling()) approval_pick_ = approval_options().size() - 1;  // pasted text is what to do
    erase_prompt_selection();
    editor_.handle(e), menu_closed_ = true, prompt_follow_ = true;
    prompt_anchor_ = prompt_end_ = editor_.cursor();
  }
}

}  // namespace ax::ui
