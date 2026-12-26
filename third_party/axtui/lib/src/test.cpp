#include "axtui/test.hpp"

#include "axtui/png.hpp"
#include "axtui/text.hpp"

namespace axtui {

namespace {
const Node* find_text(const Node& n, const std::string& s) {
  for (const Line& l : n.lines)
    if (l.text().find(s) != std::string::npos) return &n;
  for (const Node& c : n.children)
    if (const Node* f = find_text(c, s)) return f;
  return nullptr;
}
}  // namespace

Tester::Tester(AppView view, TermSize size, RunOptions options) : app_(std::move(view), std::move(options)) {
  app_.resize(size, std::nullopt);
  canvas_.resize(size.width(), size.height());
  idle();
}

void Tester::send(const Event& e) {
  app_.event(e, now_);
  if (!finished()) idle();
}

void Tester::press(Key k, bool shift) {
  Event e;
  e.key = k;
  e.shift = shift;
  send(e);
}

void Tester::type(const std::string& text) {
  for (size_t i = 0; i < text.size() && !finished();) {
    Event e;
    e.key = Key::Char;
    size_t k = i;
    e.code = decode(text, k);
    e.text = std::string(next_cluster(text, i).bytes);
    send(e);
  }
}

void Tester::mouse(Event::Mouse type, float x, float y) {
  Event e;
  e.type = Event::Type::Mouse;
  e.mouse = type;
  e.x = x;
  e.y = y;
  send(e);
}

bool Tester::click(const std::string& text) {
  const Node* n = find_text(app_.tree(), text);
  if (!n) return false;
  const float x = n->rect.x + n->rect.w / 2, y = n->rect.y + n->rect.h / 2;
  mouse(Event::Mouse::Press, x, y);
  if (!finished()) mouse(Event::Mouse::Release, x, y);
  return true;
}

void Tester::play(double seconds) {
  for (const double end = now_ + seconds; now_ < end - 1e-9 && !finished();) app_.frame(canvas_, now_ += 1 / 60.0);
}

bool Tester::idle() { return app_.frame(canvas_, now_ += 1 / 60.0) < 0; }

std::string Tester::text() {
  std::vector<Piece> out;
  selected(app_.tree(), app_.font(), 0, 0, {-1e7f, -1e7f, 1e7f, 1e7f, true}, out);
  return join(std::move(out));
}

bool Tester::shows(const std::string& s) { return text().find(s) != std::string::npos; }
bool Tester::save(const std::string& png) { return write_png(canvas_, png); }

}  // namespace axtui
