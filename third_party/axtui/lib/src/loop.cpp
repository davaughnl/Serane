#include "axtui/loop.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>

#include "axtui/direct.hpp"
#include "axtui/log.hpp"
#include "axtui/presenter.hpp"

namespace axtui {

namespace {
int g_pipe[2] = {-1, -1};
volatile sig_atomic_t g_quit = 0, g_resized = 0;

void poke() {
  const int saved = errno;
  [[maybe_unused]] ssize_t n = ::write(g_pipe[1], "x", 1);
  errno = saved;
}
void on_quit(int) { g_quit = 1, poke(); }
void on_resize(int) { g_resized = 1, poke(); }

void handle(int sig, void (*f)(int)) {
  struct sigaction sa{};
  sa.sa_handler = f;
  sigemptyset(&sa.sa_mask);
  sigaction(sig, &sa, nullptr);
}
}  // namespace

void wake() {
  if (g_pipe[1] >= 0) poke();
}

std::string run(App& app, LoopOptions options) {
  if (g_pipe[0] < 0) {
    if (pipe(g_pipe) != 0) return "couldn't create a pipe";
    for (int fd : g_pipe) {
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
      fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
  }
  for (int sig : {SIGTERM, SIGHUP, SIGINT}) handle(sig, on_quit);
  handle(SIGWINCH, on_resize);
  signal(SIGPIPE, SIG_IGN);

  Terminal term;
  if (std::string e = term.open(options.held_keys, options.track_theme); !e.empty()) return e;
  Presenter presenter(term);
  Canvas canvas;
  const auto start = std::chrono::steady_clock::now();
  auto now = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };
  auto fit = [&] {
    if (canvas.width() > 1 && !term.direct()) presenter.reset();
    canvas.resize(term.size().width(), term.size().height());
    app.resized(term.size(), term);
  };
  fit();

  // Over SSH each frame crosses the network, so draw fewer.
  const double least = 1.0 / std::min(std::clamp(options.fps, 1, 120), Terminal::remote() && !term.direct() ? 20 : 120);
  DirectLink* const direct = term.direct();
  double next = 0, drawn = -1, next_theme = 2;
  bool alive = true;
  uint64_t frames = 0;
  std::vector<Event> events;
  alive = term.read(events);  // what was typed during the checks
  for (const Event& e : events) app.event(e, now());
  while (alive && !g_quit && !app.finished()) {
    double wait = next < 0 ? -1 : std::max(0.0, next - now());
    if (options.track_theme && !direct) {
      const double until_theme = std::max(0.0, next_theme - now());
      wait = wait < 0 ? until_theme : std::min(wait, until_theme);
    }
    if (term.escape_pending()) wait = wait < 0 ? 0.03 : std::min(wait, 0.03);
    pollfd fds[2] = {{term.input_fd(), POLLIN, 0}, {g_pipe[0], POLLIN, 0}};
    const int ready = poll(fds, 2, wait < 0 ? -1 : static_cast<int>(std::ceil(wait * 1000)));
    if (ready < 0 && errno != EINTR) break;

    if (options.track_theme && !direct && now() >= next_theme) {
      term.query_colors();
      next_theme = now() + 2;
    }
    bool draw = next >= 0 && now() >= next;
    events.clear();
    if (ready > 0 && fds[0].revents) {
      alive = term.read(events);
      if (term.image_failed()) draw = true;  // to send it all again another way
      // A frame that waited for the window to take the last one goes now.
      if (direct && alive) alive = direct->flush(canvas);
    } else if (ready == 0 && term.escape_pending()) {
      term.flush_escape(events);
    }
    if (ready > 0 && (fds[1].revents & POLLIN)) {
      char buf[256];
      while (::read(g_pipe[0], buf, sizeof buf) > 0) {
      }
      draw = true;
    }
    bool refit = false;
    if (g_resized) {
      g_resized = 0;
      refit = term.refresh_size();
    }
    for (const Event& e : events) {
      if (e.type == Event::Type::Resize) {
        refit = true;
      } else if (e.is_ctrl('z') && !direct) {
        term.suspend();
        refit = true;
      } else {
        app.event(e, now());
      }
      draw = true;
    }
    if (refit) {
      fit();
      draw = true;
    }
    if (!draw || !alive || app.finished()) continue;
    if (const double early = drawn + least - now(); early > 0.001) {
      next = drawn + least;  // gather input that arrives together into one frame
      continue;
    }
    drawn = now();
    ++frames;
    const double delay = app.frame(canvas, drawn);
    next = delay < 0 ? -1 : drawn + std::max(delay, least);
    float cx, cy;
    app.caret(cx, cy);
    if (direct) {
      direct->caret(cx, cy);
      alive = direct->present(canvas);
    } else {
      alive = presenter.present(canvas, cx, cy);
    }
  }
  log("%llu frames in %.1f s, %s", static_cast<unsigned long long>(frames), now(), direct ? "drawing mode" : "through the terminal");
  term.close();
  return "";
}

}  // namespace axtui
