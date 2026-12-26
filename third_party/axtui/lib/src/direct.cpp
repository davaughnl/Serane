#include "axtui/direct.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>

#include "axtui/log.hpp"
#include "axtui/text.hpp"

namespace axtui {

using wire::Value;

namespace {
constexpr int kVersion = 1;

std::optional<Color> hex_color(const std::string& s) {
  if (s.size() != 6) return std::nullopt;
  char* end = nullptr;
  const unsigned long v = std::strtoul(s.c_str(), &end, 16);
  if (!end || *end) return std::nullopt;
  return rgb(static_cast<uint32_t>(v));
}

Key key_named(const std::string& k) {
  static const std::pair<const char*, Key> names[] = {
      {"Char", Key::Char},   {"Enter", Key::Enter}, {"Tab", Key::Tab},       {"Backspace", Key::Backspace}, {"Delete", Key::Delete},
      {"Escape", Key::Escape}, {"Up", Key::Up},     {"Down", Key::Down},     {"Left", Key::Left},           {"Right", Key::Right},
      {"Home", Key::Home},   {"End", Key::End},     {"PageUp", Key::PageUp}, {"PageDown", Key::PageDown}};
  for (const auto& [name, key] : names)
    if (k == name) return key;
  return Key::None;  // F1 and others the library doesn't have yet
}

std::u32string utf32(const std::string& s) {
  std::u32string out;
  for (size_t i = 0; i < s.size();) out += decode(s, i);
  return out;
}

void set_mods(Event& e, const Value& m) {
  e.shift = m.has("mods", "shift");
  e.ctrl = m.has("mods", "ctrl");
  e.alt = m.has("mods", "alt");
}
}  // namespace

std::unique_ptr<DirectLink> DirectLink::connect(int timeout_ms) {
  const char* v = std::getenv("AXTUI_DIRECT");
  if (!v || !*v) return nullptr;
  // To compare with, or to rule drawing mode out: draw through the terminal as anywhere else.
  if (const char* off = std::getenv("AXTUI_NO_DIRECT"); off && std::string(off) == "1") return nullptr;
  char* end = nullptr;
  const long fd = std::strtol(v, &end, 10);
  // Programs this one starts shouldn't think they can draw in the window too.
  unsetenv("AXTUI_DIRECT");
  if (!end || *end || fd < 0) return nullptr;
  int type = 0;
  socklen_t len = sizeof type;
  if (getsockopt(static_cast<int>(fd), SOL_SOCKET, SO_TYPE, &type, &len) != 0 || type != SOCK_STREAM) return nullptr;
  fcntl(static_cast<int>(fd), F_SETFD, FD_CLOEXEC);
  return connect_fd(static_cast<int>(fd), timeout_ms);
}

std::unique_ptr<DirectLink> DirectLink::connect_fd(int fd, int timeout_ms) {
  std::unique_ptr<DirectLink> link(new DirectLink(fd));
#if defined(SO_NOSIGPIPE)
  const int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
  link->send(Value::message("hello").set("version", kVersion));
  if (!link->wait_for_surface(timeout_ms)) {
    log("drawing mode: the window didn't answer");
    return nullptr;
  }
  log("drawing mode: %dx%d px, cell %dx%d", link->surface_.width, link->surface_.height, link->surface_.cell_w, link->surface_.cell_h);
  return link;
}

DirectLink::~DirectLink() {
  send(Value::message("end"));
  unmap();
  if (fd_ >= 0) ::close(fd_);
}

void DirectLink::unmap() {
  if (pixels_) munmap(pixels_, mapped_);
  pixels_ = nullptr, mapped_ = 0;
}

bool DirectLink::wait_for_surface(int timeout_ms) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  bool hello = false;
  std::vector<Event> ignored;
  for (;;) {
    if (!pump()) return false;
    for (auto it = inbox_.begin(); it != inbox_.end();) {
      const std::string t = it->type();
      if (t == "hello") {
        hello = it->num("version") >= 1;
        it = inbox_.erase(it);
      } else if (t == "surface" && hello) {
        if (!map(*it)) return false;
        it = inbox_.erase(it);
        return true;
      } else {
        ++it;  // input that came early stays for read()
      }
    }
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
    if (left <= 0) return false;
    pollfd p{fd_, POLLIN, 0};
    poll(&p, 1, static_cast<int>(left));
  }
}

bool DirectLink::pump() {
  char buf[64 * 1024];
  for (;;) {
    const ssize_t n = ::recv(fd_, buf, sizeof buf, 0);
    if (n > 0) {
      lines_.feed(buf, static_cast<size_t>(n));
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) closed_ = true;
    break;
  }
  std::string line;
  while (lines_.next(line)) {
    Value m;
    if (wire::parse(line, m) && m.kind == Value::Kind::Object) inbox_.push_back(std::move(m));
  }
  return !closed_ || !inbox_.empty();
}

bool DirectLink::map(const Value& m) {
  Surface s;
  s.generation = static_cast<uint64_t>(m.num("generation"));
  s.width = static_cast<int>(m.num("width"));
  s.height = static_cast<int>(m.num("height"));
  s.stride = static_cast<int>(m.num("stride"));
  s.cell_w = std::max(1, static_cast<int>(m.num("cell_w", 8)));
  s.cell_h = std::max(1, static_cast<int>(m.num("cell_h", 16)));
  s.scale = static_cast<float>(m.num("scale", 1));
  s.background = hex_color(m.str("background"));
  s.foreground = hex_color(m.str("foreground"));
  if (s.width <= 0 || s.height <= 0 || s.stride < s.width * 4) return false;
  const std::string path = m.str("path");
  const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) return false;
  const size_t size = static_cast<size_t>(s.stride) * static_cast<size_t>(s.height);
  void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  ::close(fd);
  if (p == MAP_FAILED) return false;
  unmap();
  pixels_ = static_cast<uint8_t*>(p), mapped_ = size;
  surface_ = s;
  in_flight_ = false;  // a present for the old surface is answered, but nothing waits on it now
  return true;
}

bool DirectLink::read(std::vector<Event>& out, bool held_keys) {
  const bool open = pump();
  auto messages = std::move(inbox_);
  inbox_.clear();
  for (const Value& m : messages)
    if (!handle(m, out, held_keys)) return false;
  return open;
}

bool DirectLink::handle(const Value& m, std::vector<Event>& out, bool held_keys) {
  const std::string t = m.type();
  if (t == "presented") {
    if (static_cast<uint64_t>(m.num("generation")) == surface_.generation) in_flight_ = false;
  } else if (t == "surface") {
    if (map(m)) {
      Event e;
      e.type = Event::Type::Resize;
      out.push_back(e);
    }
  } else if (t == "key") {
    const std::string action = m.str("action");
    if (action == "release" && !held_keys) return true;
    if (m.has("mods", "super")) return true;  // Cmd keys belong to the window's menus
    Event e;
    e.key = key_named(m.str("key"));
    if (e.key == Key::None) return true;
    set_mods(e, m);
    e.release = action == "release";
    if (e.key == Key::Char) {
      const std::string ch = m.str("char"), text = m.str("text");
      e.text = !text.empty() && !e.ctrl && !e.alt ? text : ch;
      const std::u32string code = utf32(ch);
      e.code = code.empty() ? 0 : code[0];
      if (e.text.empty()) return true;
    }
    out.push_back(std::move(e));
  } else if (t == "text") {
    for (char32_t c : utf32(m.str("text"))) {
      if (c < 32) continue;
      Event e;
      e.key = Key::Char;
      e.code = c;
      append_utf8(e.text, c);
      out.push_back(std::move(e));
    }
  } else if (t == "paste") {
    Event e;
    e.type = Event::Type::Paste;
    e.text = m.str("text");
    out.push_back(std::move(e));
  } else if (t == "mouse" || t == "wheel") {
    Event e;
    e.type = Event::Type::Mouse;
    set_mods(e, m);
    e.x = static_cast<float>(m.num("x"));
    e.y = static_cast<float>(m.num("y"));
    if (t == "wheel") {
      const double dy = m.num("dy");
      e.mouse = dy > 0 ? Event::Mouse::WheelUp : dy < 0 ? Event::Mouse::WheelDown : Event::Mouse::WheelOther;
    } else {
      const std::string action = m.str("action");
      e.button = static_cast<int>(m.num("button", -1));
      if (action == "press") e.mouse = Event::Mouse::Press;
      else if (action == "release") e.mouse = Event::Mouse::Release;
      else e.mouse = e.button >= 0 ? Event::Mouse::Drag : Event::Mouse::Move;
      if (e.button < 0) e.button = 0;
    }
    out.push_back(std::move(e));
  } else if (t == "focus") {
    if (!held_keys) return true;  // as in a terminal, only for apps that asked for held keys
    Event e;
    e.type = Event::Type::Focus;
    e.focused = m.flag("focused", true);
    out.push_back(std::move(e));
  } else if (t == "close") {
    return false;
  }
  return true;
}

bool DirectLink::present(const Canvas& c) {
  if (closed_ || !pixels_) return !closed_;
  if (in_flight_) {
    waiting_ = true;
    return true;
  }
  waiting_ = false;
  const int w = std::min(c.width(), surface_.width), h = std::min(c.height(), surface_.height);
  // Only rows that changed are copied, and told: as bands of rows, each as wide as what changed in it.
  auto rects = Value::array();
  int band_top = -1, band_x0 = 0, band_x1 = 0;
  auto close_band = [&](int bottom) {
    if (band_top < 0) return;
    rects.items.push_back(Value::array({band_x0, band_top, band_x1 - band_x0, bottom - band_top}));
    band_top = -1;
  };
  const size_t row_bytes = static_cast<size_t>(w) * 4;
  for (int y = 0; y < h; ++y) {
    const uint8_t* src = c.row(y);
    uint8_t* dst = pixels_ + static_cast<size_t>(y) * static_cast<size_t>(surface_.stride);
    if (std::memcmp(src, dst, row_bytes) == 0) {
      close_band(y);
      continue;
    }
    // The first and last pixels that differ.
    int x0 = 0, x1 = w;
    const auto* s32 = reinterpret_cast<const uint32_t*>(src);
    const auto* d32 = reinterpret_cast<const uint32_t*>(dst);
    while (x0 < w && s32[x0] == d32[x0]) ++x0;
    while (x1 > x0 && s32[x1 - 1] == d32[x1 - 1]) --x1;
    std::memcpy(dst + x0 * 4, src + x0 * 4, static_cast<size_t>(x1 - x0) * 4);
    if (band_top < 0) band_top = y, band_x0 = x0, band_x1 = x1;
    else band_x0 = std::min(band_x0, x0), band_x1 = std::max(band_x1, x1);
    // Keep bands short enough that a change at the top and one at the bottom don't copy the middle.
    if (y - band_top >= 63) close_band(y + 1);
  }
  close_band(h);
  if (rects.items.empty()) {
    ++unchanged_;
    return true;
  }
  ++frames_;
  in_flight_ = true;
  send(Value::message("present").set("generation", surface_.generation).set("rects", std::move(rects)));
  return !closed_;
}

void DirectLink::caret(float x, float y) {
  if (x == caret_x_ && y == caret_y_) return;
  caret_x_ = x, caret_y_ = y;
  send(Value::message("caret").set("x", x).set("y", y).set("w", 2).set("h", surface_.cell_h));
}

void DirectLink::copy(const std::string& text) { send(Value::message("copy").set("text", text)); }
void DirectLink::title(const std::string& text) { send(Value::message("title").set("text", text)); }
void DirectLink::notify(const std::string& title, const std::string& body) {
  send(Value::message("notify").set("title", title).set("body", body));
}

void DirectLink::send(const Value& message) {
  if (closed_) return;
  std::string line = wire::dump(message);
  line += '\n';
  std::string_view rest = line;
  while (!rest.empty()) {
    const ssize_t n = ::send(fd_, rest.data(), rest.size(), 0
#if defined(MSG_NOSIGNAL)
                                                                | MSG_NOSIGNAL
#endif
    );
    if (n > 0) {
      rest.remove_prefix(static_cast<size_t>(n));
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      pollfd p{fd_, POLLOUT, 0};  // the window is behind: wait for it, briefly
      if (poll(&p, 1, 1000) <= 0) {
        closed_ = true;
        return;
      }
    } else {
      closed_ = true;
      return;
    }
  }
}

}  // namespace axtui
