// Drawing mode, the program's side (docs/drawing-mode.md): inside AXTUI Desktop, frames go into
// memory shared with the window instead of through the terminal. Terminal uses this by itself
// when the window offers it; apps don't need to know.
#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "axtui/canvas.hpp"
#include "axtui/input.hpp"
#include "axtui/wire.hpp"

namespace axtui {

class DirectLink {
 public:
  struct Surface {
    uint64_t generation = 0;
    int width = 0, height = 0, stride = 0, cell_w = 8, cell_h = 16;
    float scale = 1;
    std::optional<Color> background, foreground;
  };

  // Connects if the window offered drawing mode (AXTUI_DIRECT), waiting up to `timeout_ms`
  // for its first surface. Null if it isn't there or didn't answer.
  static std::unique_ptr<DirectLink> connect(int timeout_ms = 2000);
  // On a socket already open, such as one end of a socketpair in a test.
  static std::unique_ptr<DirectLink> connect_fd(int fd, int timeout_ms = 2000);
  ~DirectLink();
  DirectLink(const DirectLink&) = delete;
  DirectLink& operator=(const DirectLink&) = delete;

  int fd() const { return fd_; }
  const Surface& surface() const { return surface_; }

  // Reads what has arrived, as events. A new surface gives an Event::Type::Resize. Key releases
  // come only with `held_keys`. Returns false once the window has gone.
  bool read(std::vector<Event>& out, bool held_keys);

  // Shows a canvas of the surface's size: copies the parts that changed and tells the window.
  // While the window is still copying the last frame this one waits; call flush() after read()
  // to send it. Returns false once the window has gone.
  bool present(const Canvas& canvas);
  bool flush(const Canvas& canvas) { return !waiting_ || present(canvas); }
  // Frames presented, and those that changed nothing, for tests and logs.
  uint64_t frames() const { return frames_; }
  uint64_t unchanged() const { return unchanged_; }

  void caret(float x, float y);
  void copy(const std::string& text);
  void title(const std::string& text);
  void notify(const std::string& title, const std::string& body);
  void send(const wire::Value& message);

 private:
  explicit DirectLink(int fd) : fd_(fd) {}
  bool wait_for_surface(int timeout_ms);
  bool pump();  // reads into the inbox; false once closed
  bool handle(const wire::Value& m, std::vector<Event>& out, bool held_keys);
  bool map(const wire::Value& m);
  void unmap();

  int fd_ = -1;
  wire::Lines lines_;
  std::vector<wire::Value> inbox_;
  Surface surface_;
  uint8_t* pixels_ = nullptr;
  size_t mapped_ = 0;
  bool closed_ = false, in_flight_ = false, waiting_ = false;
  float caret_x_ = -1, caret_y_ = -1;
  uint64_t frames_ = 0, unchanged_ = 0;
};

}  // namespace axtui
