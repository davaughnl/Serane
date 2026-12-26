#include "axtui/ui.hpp"

#include <cmath>
#include <cstdio>

namespace axtui {

namespace {
// Without release events, a key counts as held for this long after each press.
constexpr double kHoldGuess = 0.12;

char32_t key_code(Key k) { return static_cast<char32_t>(-1 - static_cast<int>(k)); }

void collect(const Node& n, std::vector<std::string>& out) {
  if (n.on_key_ && !n.id_.empty()) out.push_back(n.id_);
  for (const Node& c : n.children) {
    if (n.kind == Node::Kind::Layers && c.block_) out.clear();
    collect(c, out);
  }
}

Node* find(Node& n, const std::string& id) {
  if (n.id_ == id) return &n;
  for (Node& c : n.children)
    if (Node* f = find(c, id)) return f;
  return nullptr;
}

}  // namespace

bool Ui::down(char c) const {
  auto it = down_.find(static_cast<unsigned char>(c));
  return it != down_.end() && (held_keys || now - it->second < kHoldGuess);
}

bool Ui::down(Key k) const {
  auto it = down_.find(key_code(k));
  return it != down_.end() && (held_keys || now - it->second < kHoldGuess);
}

void Ui::copy(const std::string& text) { copied_ = text; }

void Ui::next_frame(double seconds) {
  if (std::isnan(seconds)) return;
  seconds = std::max(0.0, seconds);
  next_ = next_ < 0 ? seconds : std::min(next_, seconds);
}

float Ui::animate(const std::string& id, float target, float speed) {
  auto [it, made] = moving_.try_emplace(id, Moving{target, now});
  Moving& m = it->second;
  if (made || !motion || !std::isfinite(target) || !std::isfinite(m.value)) {
    m = {target, now};
    return target;
  }
  // By time, not by call, because the view can run more than once for a frame. After a
  // pause it continues from where it was.
  const double passed = std::min(now - m.at, 0.05);
  m.at = now;
  m.value += (target - m.value) * static_cast<float>(1 - std::exp(-passed * speed));
  if (std::fabs(target - m.value) <= std::max(1e-3f, std::fabs(target) * 1e-4f)) m.value = target;
  else next_frame();
  return m.value;
}

void Ui::post(std::function<void()> f) {
  {
    std::lock_guard<std::mutex> g(mu_);
    posted_.push_back(std::move(f));
  }
  wake();
}

Runtime::Runtime(AppView view, RunOptions options) : view_(std::move(view)), opt_(std::move(options)) {
  ui_.motion = opt_.motion;
  resize(size_, std::nullopt);
}

void Runtime::resized(const TermSize& size, Terminal& term) {
  term_ = &term;
  ui_.held_keys = term.held_keys();
  resize(size, term.background());
  if (opt_.loop.track_theme)
    ui_.theme = Theme::for_terminal(opt_.background.value_or(term.background().value_or(rgb(0x0b0b0b))), term.colors());
}

void Runtime::resize(const TermSize& size, std::optional<Color> background) {
  if (!font_ || size.cell_w != size_.cell_w) font_ = std::make_unique<Font>(opt_.font, static_cast<float>(size.cell_w));
  size_ = size;
  ui_.theme = Theme::for_background(opt_.background ? *opt_.background : background.value_or(rgb(0x0b0b0b)));
  ui_.ch = font_->advance();
  ui_.lh = font_->line_height();
  ui_.width = static_cast<float>(size.width());
  ui_.height = static_cast<float>(size.height());
  ui_.down_.clear();  // a release could have been missed, such as during Ctrl-Z
  stale_ = true;
}

void Runtime::build_once(const Event* e) {
  ui_.event_ = e;
  tree_ = view_(ui_);
  ui_.event_ = nullptr;
  layout(tree_, *font_, ui_.width, ui_.height);
  focusable_.clear();
  collect(tree_, focusable_);
  stale_ = false;
}

void Runtime::build(const Event* e) {
  build_once(e);
  if (std::find(focusable_.begin(), focusable_.end(), ui_.focus_) != focusable_.end()) return;
  // What was focused is gone. Build again, because the view shows what's focused.
  const std::string first = focusable_.empty() ? "" : focusable_.front();
  if (ui_.focus_ == first) return;
  ui_.focus_ = first;
  build_once(nullptr);
}

void Runtime::event(const Event& e, double now) {
  ui_.now = now;
  ui_.dt = 0;
  if (e.type == Event::Type::Focus) {
    if (!e.focused) ui_.down_.clear();
    return;
  }
  if (e.type == Event::Type::Key) {
    const char32_t code = e.key == Key::Char ? e.code : key_code(e.key);
    if (e.release) {
      ui_.down_.erase(code);
      return;
    }
    ui_.down_[code] = now;
    if (opt_.ctrl_c_quits && e.is_ctrl('c')) return ui_.quit(130);
  }
  // Earlier input may have changed something, so handlers from before it can't be trusted.
  if (stale_) build(nullptr);
  if (e.type == Event::Type::Mouse ? mouse(e) : use(e)) {
    stale_ = true;
    return;
  }
  build(&e);
  stale_ = true;
}

bool Runtime::use(const Event& e) {
  if (Node* n = ui_.focus_.empty() ? nullptr : find(tree_, ui_.focus_); n && n->on_key_) {
    auto f = n->on_key_;
    if (f(e)) return true;
  }
  if (e.type != Event::Type::Key || e.key != Key::Tab || focusable_.size() < 2) return false;
  size_t at = static_cast<size_t>(std::find(focusable_.begin(), focusable_.end(), ui_.focus_) - focusable_.begin());
  ui_.focus_ = focusable_[(at + (e.shift ? focusable_.size() - 1 : 1)) % focusable_.size()];
  return true;
}

bool Runtime::mouse(const Event& e) {
  ui_.mouse_x = e.x;
  ui_.mouse_y = e.y;
  auto send = [&](Node& n, Mouse::Type type) {
    auto f = n.on_mouse_;
    f({type, e.x - n.rect.x, e.y - n.rect.y, n.rect.w, n.rect.h});
  };
  switch (e.mouse) {
    case Event::Mouse::WheelUp:
    case Event::Mouse::WheelDown: {
      const double by = (e.mouse == Event::Mouse::WheelUp ? -1 : 1) * ui_.lh * 1.5;
      const std::vector<Node*> under = path(tree_, e.x, e.y);
      for (auto n = under.rbegin(); n != under.rend(); ++n) {
        if (!(*n)->scroll_) continue;
        const double before = (*n)->scroll_->target;
        (*n)->scroll_->by(by);
        if ((*n)->scroll_->target != before) return true;  // otherwise scroll what it's in
      }
      return false;
    }
    case Event::Mouse::Press: {
      if (e.button != 0) return false;
      ui_.mouse_down = true;
      const std::vector<Node*> under = path(tree_, e.x, e.y);
      bool used = false;
      for (auto n = under.rbegin(); n != under.rend(); ++n)
        if ((*n)->on_key_ && !(*n)->id_.empty()) {
          ui_.focus_ = (*n)->id_;
          used = true;
          break;
        }
      for (auto n = under.rbegin(); n != under.rend(); ++n) {
        if ((*n)->on_mouse_) {
          dragging_ = (*n)->id_;
          send(**n, Mouse::Type::Press);
          return true;
        }
        if ((*n)->on_click_) {
          auto f = (*n)->on_click_;
          f();
          return true;
        }
      }
      return used;
    }
    case Event::Mouse::Drag:
    case Event::Mouse::Release: {
      const bool release = e.mouse == Event::Mouse::Release;
      if (release) ui_.mouse_down = false;
      if (dragging_.empty()) return false;
      Node* n = find(tree_, dragging_);
      if (n && n->on_mouse_) send(*n, release ? Mouse::Type::Release : Mouse::Type::Drag);
      if (release || !n) dragging_.clear();
      return true;
    }
    default:
      return true;  // the next frame shows it, so there's no need to build for every movement
  }
}

void Runtime::hover() {
  for (Node* n : path(tree_, ui_.mouse_x, ui_.mouse_y)) n->hovered = true;
}

double Runtime::frame(Canvas& c, double now) {
  ui_.dt = last_ < 0 ? 0 : std::clamp(now - last_, 0.0, 0.1);
  ui_.now = now;
  last_ = now;
  ui_.next_ = -1;
  std::vector<std::function<void()>> posted;
  {
    std::lock_guard<std::mutex> g(ui_.mu_);
    posted.swap(ui_.posted_);
  }
  for (auto& f : posted) f();
  for (auto& [id, s] : ui_.scrolls_)
    if (s.step(ui_.dt, ui_.motion)) ui_.next_frame();
  build(nullptr);
  // Adding content at the end of a sticky area moves its target.
  for (auto& [id, s] : ui_.scrolls_)
    if (std::fabs(s.target - s.y) >= 0.5) ui_.next_frame();
  hover();
  if (!ui_.copied_.empty()) {
    if (term_) term_->copy(ui_.copied_);
    ui_.copied_.clear();
  }
  ui_.caret_x = ui_.caret_y = 0;
  c.clear(ui_.theme.bg);
  Paint p{c, *font_};
  paint(tree_, p, 0, 0);
  return ui_.next_;
}

void Runtime::caret(float& x, float& y) const {
  x = ui_.caret_x;
  y = ui_.caret_y;
}

int run(AppView view, RunOptions options) {
  Runtime app(std::move(view), options);
  if (std::string e = run(app, options.loop); !e.empty()) {
    std::fprintf(stderr, "Can't start: %s.\nIt works in terminals such as Rex, Ghostty, kitty and WezTerm.\n", e.c_str());
    return 1;
  }
  return app.code();
}

}  // namespace axtui
