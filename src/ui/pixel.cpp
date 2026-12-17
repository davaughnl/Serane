#include "ui/pixel.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>

#include "axtui/loop.hpp"
#include "repl.hpp"
#include "ui/bridge.hpp"
#include "ui/view.hpp"

namespace ax::ui {

namespace {
// The view, with the agent's thread started once the interface is on the screen: if it can't be
// shown, nothing has run, and the text interface takes over as if this hadn't been tried.
class Started : public axtui::App {
 public:
  Started(View& view, std::function<void()> on_start) : view_(view), on_start_(std::move(on_start)) {}
  void resized(const axtui::TermSize& size, axtui::Terminal& term) override { view_.resized(size, term); }
  void event(const axtui::Event& e, double now) override { view_.event(e, now); }
  double frame(axtui::Canvas& c, double now) override {
    if (on_start_) std::exchange(on_start_, nullptr)();
    return view_.frame(c, now);
  }
  bool finished() const override { return view_.finished(); }
  void caret(float& x, float& y) const override { view_.caret(x, y); }
  bool started() const { return !on_start_; }

 private:
  View& view_;
  std::function<void()> on_start_;
};

// Whether to try: the terminal is one known to show images with the kitty graphics protocol, or PIKACHU_UI=pixel
// says to try anyway. Trying costs a moment, and a terminal that doesn't answer the checks costs more.
bool worth_trying() {
  auto env = [](const char* name) { const char* v = std::getenv(name); return std::string(v ? v : ""); };
  if (env("PIKACHU_UI") == "pixel") return true;
  if (!env("TMUX").empty() || !env("STY").empty()) return false;
  const std::string program = env("TERM_PROGRAM"), term = env("TERM");
  return program == "rex" || program == "gx" || program == "ghostty" || program == "WezTerm" || !env("KITTY_WINDOW_ID").empty() ||
         term == "xterm-kitty" || term == "xterm-ghostty";
}

std::string with_tilde(std::string path) {
  const char* home = std::getenv("HOME");
  const size_t n = home ? std::strlen(home) : 0;
  if (n > 1 && path.compare(0, n, home) == 0 && (path.size() == n || path[n] == '/')) path = "~" + path.substr(n);
  return path;
}
}  // namespace

bool run_pixel(Repl& repl, const std::function<void()>& start) {
  if (!worth_trying()) return false;
  Bridge bridge(repl);
  View::Options opt;
  opt.cwd = with_tilde(repl.agent().config().cwd);
  opt.motion = !std::getenv("NO_MOTION");
  if (const char* f = std::getenv("PIKACHU_FONT"); f && *f) opt.font = f;
  if (const char* bg = std::getenv("PIKACHU_BACKGROUND"); bg && *bg) {
    if (*bg == '#') ++bg;
    if (std::strlen(bg) == 6 && std::all_of(bg, bg + 6, [](unsigned char c) { return std::isxdigit(c); }))
      opt.background = axtui::rgb(static_cast<uint32_t>(std::strtoul(bg, nullptr, 16)));
  }
  View view(bridge, opt);
  bridge.show_on(view);

  Frontend& before = repl.frontend();
  Term& term = repl.term();
  repl.set_frontend(bridge);
  repl.may_pick = false;
  set_screen_owned(true);
  term.set_sink([&bridge](std::string_view text, const char* style) { bridge.print(text, style); });
  Started app(view, [&] { bridge.start(start); });
  const std::string error = axtui::run(app);
  bridge.stop();
  term.set_sink(nullptr);
  set_screen_owned(false);
  repl.may_pick = true;
  repl.set_frontend(before);
  if (!app.started()) return false;  // it couldn't show anything: `error` says why, and the text interface will do
  (void)error;
  repl.finish(bridge.unsent());
  return true;
}

}  // namespace ax::ui
