// Shows a canvas with the kitty graphics protocol, sending only the parts that changed.
#pragma once
#include <deque>
#include <string>
#include <vector>

#include "axtui/canvas.hpp"
#include "axtui/terminal.hpp"

namespace axtui {

class Presenter {
 public:
  explicit Presenter(Terminal& t);
  ~Presenter();
  Presenter(const Presenter&) = delete;
  Presenter& operator=(const Presenter&) = delete;

  void reset();  // after a resize: send everything again
  // The caret's position lets input methods open their window next to it.
  bool present(const Canvas& c, float caret_x, float caret_y);

  struct Stats { size_t tiles = 0, bytes = 0; };
  const Stats& last() const { return stats_; }

 private:
  // An image covering whole cells. Each update uses the tile's other id and then deletes
  // the old image, so there is never a gap on screen.
  struct Tile { int x, y, w, h; bool second = false, shown = false; };
  void build(const Canvas& c);
  bool changed(const Canvas& c, const Tile& t) const;
  // Can run on any thread: it changes nothing in the presenter.
  void send(std::string& out, const std::string& pixels, const Tile& t, uint32_t id, uint64_t serial) const;

  Terminal& term_;
  uint32_t base_;
  uint64_t serial_ = 0;
  int frames_ = 0;
  std::vector<Tile> tiles_;
  std::vector<uint8_t> shown_;
  int w_ = 0, h_ = 0;
  // The terminal deletes each object after reading it. These are only for cleaning up
  // after a terminal that quit first.
  std::deque<std::string> names_;
  Stats stats_;
};

}  // namespace axtui
