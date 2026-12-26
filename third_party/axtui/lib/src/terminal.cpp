#include "axtui/terminal.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <termios.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "axtui/direct.hpp"
#include "axtui/log.hpp"
#include "axtui/text.hpp"

namespace axtui {

namespace {
termios g_saved;
volatile sig_atomic_t g_entered = 0;

// Delete our images, then undo enter() in reverse.
constexpr char kLeave[] =
    "\x1b[?2026l\x1b_Ga=d,d=A,q=2\x1b\\\x1b[<u\x1b[?1004l\x1b[?2004l\x1b[?1016l\x1b[?1006l\x1b[?1003l\x1b[0m\x1b[?25h\x1b[?1049l";

void on_crash(int sig) {
  if (g_entered) {
    g_entered = 0;
    [[maybe_unused]] ssize_t n = ::write(STDOUT_FILENO, kLeave, sizeof kLeave - 1);
    tcsetattr(STDIN_FILENO, TCSANOW, &g_saved);
  }
  signal(sig, SIG_DFL);
  raise(sig);
}

int hex_byte(const std::string& s) {  // "f", "ff", "fff" or "ffff", as a byte
  if (s.empty() || s.size() > 4) return 0;
  long v = std::strtol(s.c_str(), nullptr, 16);
  long max = (1L << (4 * s.size())) - 1;
  return static_cast<int>(v * 255 / max);
}
}  // namespace

Terminal::Terminal() = default;
Terminal::~Terminal() { close(); }

int Terminal::input_fd() const { return direct_ ? direct_->fd() : STDIN_FILENO; }

bool Terminal::write(std::string_view s) {
  if (direct_) return true;  // the window shows our frames, not the terminal
  while (!s.empty()) {
    ssize_t n = ::write(STDOUT_FILENO, s.data(), s.size());
    if (n > 0) s.remove_prefix(static_cast<size_t>(n));
    else if (n < 0 && errno == EAGAIN) {
      pollfd p{STDOUT_FILENO, POLLOUT, 0};
      poll(&p, 1, 1000);
    } else if (n < 0 && errno == EINTR) continue;
    else return false;
  }
  return true;
}

// Returns true for replies only this class needs.
bool Terminal::handle_reply(const std::string& r) {
  log_bytes("terminal said", r);
  if (r.rfind("_Gi=", 0) == 0 && r.rfind("_Gi=31;", 0) != 0 && r.rfind("_Gi=32;", 0) != 0) {
    // Images are sent asking only for errors, so this one failed.
    if (r.find(";OK") == std::string::npos) {
      if (!image_failed_) log("an image failed, using %s", shm_ ? "shared memory" : "direct transfer");
      image_failed_ = true;
    }
  } else if (r.rfind("_Gi=31;", 0) == 0) {
    graphics_ = r.find(";OK") != std::string::npos;
  } else if (r.rfind("_Gi=32;", 0) == 0) {
    shm_ = r.find(";OK") != std::string::npos;
  } else if (r.rfind("]10;", 0) == 0 || r.rfind("]11;", 0) == 0 || r.rfind("]4;", 0) == 0) {
    std::optional<Color>* target = nullptr;
    size_t color_at = std::string::npos;
    if (r.rfind("]10;", 0) == 0) target = &colors_.foreground, color_at = 4;
    else if (r.rfind("]11;", 0) == 0) target = &colors_.background, color_at = 4;
    else {
      char* end = nullptr;
      const long index = std::strtol(r.c_str() + 3, &end, 10);
      if (end != r.c_str() + 3 && *end == ';' && index >= 0 && index < 8) {
        target = &colors_.palette[static_cast<size_t>(index)];
        color_at = static_cast<size_t>(end - r.c_str()) + 1;
      }
    }
    if (target && (r.compare(color_at, 4, "rgb:") == 0 || r.compare(color_at, 5, "rgba:") == 0)) {
      char a[5] = "", b[5] = "", c[5] = "";
      const auto colon = r.find(':', color_at);
      if (std::sscanf(r.c_str() + colon + 1, "%4[0-9a-fA-F]/%4[0-9a-fA-F]/%4[0-9a-fA-F]", a, b, c) == 3) {
        const Color value{static_cast<uint8_t>(hex_byte(a)), static_cast<uint8_t>(hex_byte(b)), static_cast<uint8_t>(hex_byte(c)), 1};
        if (!*target || (*target)->r != value.r || (*target)->g != value.g || (*target)->b != value.b) {
          *target = value;
          colors_changed_ = true;
        }
      }
    }
  } else if (int h, w; std::sscanf(r.c_str(), "[6;%d;%dt", &h, &w) == 2) {
    if (w >= 4 && h >= 8 && w <= 200 && h <= 400) size_.cell_w = w, size_.cell_h = h;
  } else if (r.rfind("[?1016;", 0) == 0) {
    pixel_mouse_ = r[7] == '1' || r[7] == '2' || r[7] == '3';
  } else if (r.rfind("[?", 0) == 0 && r.back() == 'u') {
    keyboard_ = true;
  } else if (r.rfind("[?", 0) == 0 && r.back() == 'c') {
    done_ = true;  // every terminal answers this one, so the others have been answered or never will be
  }
  return true;
}

void Terminal::query_colors() {
  write("\x1b]10;?\x1b\\\x1b]11;?\x1b\\");
  for (int i = 0; i < 8; ++i) write("\x1b]4;" + std::to_string(i) + ";?\x1b\\");
}

std::string Terminal::open(bool held_keys, bool theme_colors) {
  want_held_ = held_keys;
  if ((direct_ = DirectLink::connect())) {
    const auto& s = direct_->surface();
    size_ = {s.width / s.cell_w, s.height / s.cell_h, s.cell_w, s.cell_h};
    colors_.background = s.background;
    colors_.foreground = s.foreground;
    keyboard_ = true;  // key releases and focus come with the window's events
    graphics_ = open_ = true;
    return "";
  }
  if (logging()) {
    auto env = [](const char* name) { const char* v = std::getenv(name); return v ? v : ""; };
    log("starting. TERM=%s TERM_PROGRAM=%s TERM_PROGRAM_VERSION=%s", env("TERM"), env("TERM_PROGRAM"), env("TERM_PROGRAM_VERSION"));
  }
  if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return "it needs a terminal for both input and output";
  if (std::getenv("TMUX") || std::getenv("STY")) return "tmux and screen don't pass images through yet";
  if (tcgetattr(STDIN_FILENO, &g_saved) != 0) return "couldn't read the terminal's settings";
  termios raw = g_saved;
  cfmakeraw(&raw);
  raw.c_cc[VMIN] = 0;
  raw.c_cc[VTIME] = 0;
  tcsetattr(STDIN_FILENO, TCSANOW, &raw);
  raw_ = true;
  refresh_size();

  // Ask for a one-pixel image to be checked, sent directly and then in shared memory.
  const std::string name = "/axtui-q" + std::to_string(getpid());
  bool have_shm = false;
  shm_unlink(name.c_str());
  if (int fd = shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600); fd >= 0) {
    have_shm = ftruncate(fd, 4) == 0;
    ::close(fd);
  }
  std::string ask = "\x1b_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\x1b\\";
  if (have_shm) ask += "\x1b_Gi=32,s=1,v=1,a=q,t=s,f=32;" + base64(name) + "\x1b\\";
  if (theme_colors) query_colors();
  ask += "\x1b]11;?\x1b\\\x1b[16t\x1b[?1016$p\x1b[?u\x1b[c";
  write(ask);

  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
  bool alive = true;
  while (!done_ && alive) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
    if (left <= 0) break;
    pollfd p{STDIN_FILENO, POLLIN, 0};
    if (poll(&p, 1, static_cast<int>(left)) > 0) alive = read(early_);
  }
  shm_unlink(name.c_str());
  // Some terminals say they can read shared memory, then show nothing and report no error
  // (Rex 1.0.2), so it's only used when asked for.
  if (const char* v = std::getenv("AXTUI_SHM"); !v || std::string(v) != "1") shm_ = false;
  log("checks %s: graphics %s, shared memory %s, cell %dx%d px, %dx%d cells, pixel mouse %s, keyboard protocol %s", done_ ? "answered" : "timed out",
      graphics_ ? "yes" : "no", shm_ ? "yes" : "no", size_.cell_w, size_.cell_h, size_.cols, size_.rows, pixel_mouse_ ? "yes" : "no",
      keyboard_ ? "yes" : "no");
  if (!graphics_) {
    close();
    return "this terminal doesn't support the kitty graphics protocol";
  }
  for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) signal(sig, on_crash);
  enter();
  colors_changed_ = false;
  return "";
}

void Terminal::enter() {
  termios raw = g_saved;
  cfmakeraw(&raw);
  raw.c_cc[VMIN] = 0;
  raw.c_cc[VTIME] = 0;
  tcsetattr(STDIN_FILENO, TCSANOW, &raw);
  raw_ = true;
  g_entered = 1;
  open_ = true;
  std::string s = "\x1b[?1049h\x1b[?25l\x1b[2J\x1b[H\x1b[?1003h\x1b[?1006h";
  if (pixel_mouse_) s += "\x1b[?1016h";
  // 27 is everything: releases, for all keys, along with the text they type.
  s += "\x1b[?2004h";
  s += held_keys() ? "\x1b[?1004h\x1b[>27u" : "\x1b[>1u";
  write(s);
}

void Terminal::leave() {
  if (open_) {
    write({kLeave, sizeof kLeave - 1});
    g_entered = 0;
    open_ = false;
  }
  if (raw_) {
    // Drop unread mouse reports, so they don't end up in the shell.
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_saved);
    raw_ = false;
  }
}

void Terminal::close() {
  if (direct_) {
    direct_.reset();
    open_ = false;
    return;
  }
  leave();
}

void Terminal::suspend() {
  if (direct_) return;  // nothing to go back to: the window is the app
  leave();
  signal(SIGTSTP, SIG_DFL);
  raise(SIGTSTP);
  enter();
  refresh_size();
}

bool Terminal::refresh_size() {
  if (direct_) {
    const auto& s = direct_->surface();
    const TermSize next{s.width / s.cell_w, s.height / s.cell_h, s.cell_w, s.cell_h};
    const bool changed = next.cols != size_.cols || next.rows != size_.rows || next.cell_w != size_.cell_w || next.cell_h != size_.cell_h;
    size_ = next;
    colors_.background = s.background;
    colors_.foreground = s.foreground;
    return changed;
  }
  winsize w{};
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) != 0) return false;
  if (w.ws_col) size_.cols = w.ws_col;
  if (w.ws_row) size_.rows = w.ws_row;
  // Used until the terminal answers with the exact cell size, which follows its zoom level.
  if (w.ws_xpixel && w.ws_ypixel && w.ws_col && w.ws_row) {
    const int cw = w.ws_xpixel / w.ws_col, ch = w.ws_ypixel / w.ws_row;
    if (!done_ || std::abs(cw - size_.cell_w) > 1 || std::abs(ch - size_.cell_h) > 1) size_.cell_w = cw, size_.cell_h = ch;
  }
  size_.cell_w = std::clamp(size_.cell_w, 4, 200);
  size_.cell_h = std::clamp(size_.cell_h, 8, 400);
  if (open_) write("\x1b[16t");
  return w.ws_col > 0 && w.ws_row > 0;
}

void Terminal::to_pixels(std::vector<Event>& events, size_t from) {
  const TermSize before = size_;
  for (size_t i = from; i < events.size(); ++i) {
    Event& e = events[i];
    if (e.type == Event::Type::Reply) {
      handle_reply(e.text);
      if (size_.cell_w != before.cell_w || size_.cell_h != before.cell_h || colors_changed_) {
        e.type = Event::Type::Resize;
        colors_changed_ = false;
      }
    } else if (e.type == Event::Type::Mouse) {
      if (pixel_mouse_) e.x -= 1, e.y -= 1;
      else e.x = (e.x - 0.5f) * size_.cell_w, e.y = (e.y - 0.5f) * size_.cell_h;
    }
  }
  events.erase(std::remove_if(events.begin() + static_cast<long>(from), events.end(),
                              [](const Event& e) { return e.type == Event::Type::Reply; }),
               events.end());
}

bool Terminal::read(std::vector<Event>& out) {
  if (direct_) {
    const bool alive = direct_->read(out, want_held_);
    for (const Event& e : out)
      if (e.type == Event::Type::Resize) refresh_size();
    return alive;
  }
  if (open_ && !early_.empty()) {
    out.insert(out.end(), early_.begin(), early_.end());
    early_.clear();
  }
  const size_t from = out.size();
  char buf[16384];
  bool any = false;
  for (;;) {
    ssize_t n = ::read(STDIN_FILENO, buf, sizeof buf);
    if (n > 0) {
      any = true;
      parser_.feed({buf, static_cast<size_t>(n)}, out);
      if (n < static_cast<ssize_t>(sizeof buf)) break;
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else if (n < 0 && errno != EAGAIN) {
      return false;
    } else {
      break;
    }
  }
  to_pixels(out, from);
  if (any) return true;
  pollfd p{STDIN_FILENO, POLLIN, 0};  // nothing to read: an idle terminal, or a closed one?
  return !(poll(&p, 1, 0) > 0 && (p.revents & (POLLHUP | POLLERR | POLLNVAL)));
}


bool Terminal::remote() { return std::getenv("SSH_CONNECTION") || std::getenv("SSH_CLIENT") || std::getenv("SSH_TTY"); }

void Terminal::copy(const std::string& text) {
  if (direct_) return direct_->copy(text);
  write("\x1b]52;c;" + base64(text) + "\x1b\\");
}

}  // namespace axtui
