#include "axtui/presenter.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <thread>

#include "axtui/log.hpp"
#include "axtui/text.hpp"

namespace axtui {

namespace {
// Big enough that a full redraw is tens of images, small enough that a blinking caret is cheap.
constexpr int kTileCols = 48, kTileRows = 4;

bool to_shared_memory(const std::string& name, const std::string& bytes) {
  int fd = shm_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
  if (fd < 0) return false;
  bool ok = ftruncate(fd, static_cast<off_t>(bytes.size())) == 0;
  void* p = ok ? mmap(nullptr, bytes.size(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
  ok = p != MAP_FAILED;
  if (ok) {
    std::memcpy(p, bytes.data(), bytes.size());
    munmap(p, bytes.size());
  }
  ::close(fd);
  if (!ok) shm_unlink(name.c_str());
  return ok;
}
}  // namespace

Presenter::Presenter(Terminal& t) : term_(t), base_((static_cast<uint32_t>(getpid()) & 0x7FFF) << 16) {}

Presenter::~Presenter() {
  for (const std::string& n : names_) shm_unlink(n.c_str());
}

void Presenter::reset() {
  std::string out;
  for (size_t i = 0; i < tiles_.size(); ++i)
    for (int k = 0; k < 2; ++k)
      if (tiles_[i].shown) out += "\x1b_Ga=d,d=I,q=2,i=" + std::to_string(base_ + i * 2 + k + 1) + "\x1b\\";
  out += "\x1b[2J";
  term_.write(out);
  tiles_.clear();
  shown_.clear();
}

void Presenter::build(const Canvas& c) {
  w_ = c.width();
  h_ = c.height();
  tiles_.clear();
  const int tw = kTileCols * term_.size().cell_w, th = kTileRows * term_.size().cell_h;
  for (int y = 0; y < h_; y += th)
    for (int x = 0; x < w_; x += tw) tiles_.push_back({x, y, std::min(tw, w_ - x), std::min(th, h_ - y)});
}

bool Presenter::changed(const Canvas& c, const Tile& t) const {
  if (!t.shown) return true;
  for (int y = t.y; y < t.y + t.h; ++y) {
    const size_t at = (static_cast<size_t>(y) * w_ + t.x) * 4;
    if (std::memcmp(c.data() + at, shown_.data() + at, static_cast<size_t>(t.w) * 4) != 0) return true;
  }
  return false;
}

void Presenter::send(std::string& out, const std::string& pixels, const Tile& t, uint32_t id, uint64_t serial) const {
  // C=1 keeps the cursor still, and q=1 asks only for errors.
  const std::string head = "\x1b[" + std::to_string(t.y / term_.size().cell_h + 1) + ";" +
                           std::to_string(t.x / term_.size().cell_w + 1) + "H\x1b_Ga=T,q=1,C=1,f=32,i=" + std::to_string(id) +
                           ",p=1,s=" + std::to_string(t.w) + ",v=" + std::to_string(t.h);
  if (term_.shared_memory()) {
    const std::string name = "/axtui-" + std::to_string(getpid()) + "-" + std::to_string(serial);
    if (to_shared_memory(name, pixels)) {
      out += head + ",t=s;" + base64(name) + "\x1b\\";
      return;
    }
  }
  uLongf n = compressBound(pixels.size());
  std::string packed(n, '\0');
  compress2(reinterpret_cast<Bytef*>(packed.data()), &n, reinterpret_cast<const Bytef*>(pixels.data()), pixels.size(), 1);
  packed.resize(n);
  const std::string data = base64(packed);
  for (size_t i = 0; i < data.size(); i += 4096) {
    const bool more = i + 4096 < data.size();
    out += i == 0 ? head + ",t=d,o=z,m=" : std::string("\x1b_Gq=1,m=");
    out += more ? "1;" : "0;";
    out.append(data, i, 4096);
    out += "\x1b\\";
  }
}

bool Presenter::present(const Canvas& c, float caret_x, float caret_y) {
  stats_ = {};
  if (term_.image_failed()) {
    // What's on screen may be missing. Send all of it again, the slower way.
    log(term_.shared_memory() ? "switching to direct transfer, and sending everything again" : "an image failed with direct transfer too");
    if (term_.shared_memory()) {
      term_.stop_shared_memory();
      if (!tiles_.empty()) reset();
    } else {
      term_.stop_shared_memory();  // clears it, so this is logged once
    }
  }
  if (tiles_.empty() || c.width() != w_ || c.height() != h_) {
    if (!tiles_.empty()) reset();
    build(c);
    shown_.assign(static_cast<size_t>(w_) * h_ * 4, 0);
  }
  // Each changed tile is a job. Compressing is most of the work, and the tiles don't
  // depend on each other, so they're done at the same time and joined in order.
  struct Job {
    size_t tile;
    uint32_t id;
    uint64_t serial;
    std::string pixels, out;
  };
  std::vector<Job> jobs;
  for (size_t i = 0; i < tiles_.size(); ++i) {
    Tile& t = tiles_[i];
    if (!changed(c, t)) continue;
    Job job{i, 0, serial_++, {}, {}};
    job.pixels.reserve(static_cast<size_t>(t.w) * t.h * 4);
    for (int y = t.y; y < t.y + t.h; ++y) {
      const size_t at = (static_cast<size_t>(y) * w_ + t.x) * 4;
      job.pixels.append(reinterpret_cast<const char*>(c.data() + at), static_cast<size_t>(t.w) * 4);
      std::memcpy(shown_.data() + at, c.data() + at, static_cast<size_t>(t.w) * 4);
    }
    const uint32_t first = base_ + static_cast<uint32_t>(i) * 2 + 1;
    const bool next = t.shown ? !t.second : false;
    job.id = first + next;
    jobs.push_back(std::move(job));
  }
  if (jobs.empty()) return true;
  std::atomic<size_t> taken{0};
  auto work = [&] {
    for (size_t k; (k = taken++) < jobs.size();) send(jobs[k].out, jobs[k].pixels, tiles_[jobs[k].tile], jobs[k].id, jobs[k].serial);
  };
  const size_t helpers = std::min<size_t>(jobs.size(), std::max(1u, std::thread::hardware_concurrency())) - 1;
  std::vector<std::thread> threads;
  for (size_t i = 0; i < std::min<size_t>(helpers, 15); ++i) threads.emplace_back(work);
  work();
  for (std::thread& th : threads) th.join();

  std::string out = "\x1b[?2026h";  // show all of it at once
  for (Job& job : jobs) {
    Tile& t = tiles_[job.tile];
    out += job.out;
    // Only now is the old image replaced, so there's never a gap on screen.
    if (t.shown) out += "\x1b_Ga=d,d=I,q=2,i=" + std::to_string(job.id == base_ + job.tile * 2 + 1 ? job.id + 1 : job.id - 1) + "\x1b\\";
    if (term_.shared_memory()) {
      names_.push_back("/axtui-" + std::to_string(getpid()) + "-" + std::to_string(job.serial));
      if (names_.size() > 512) names_.pop_front();
    }
    t.second = job.id != base_ + job.tile * 2 + 1;
    t.shown = true;
    ++stats_.tiles;
  }
  const TermSize& s = term_.size();
  out += "\x1b[" + std::to_string(std::clamp(static_cast<int>(caret_y) / s.cell_h + 1, 1, s.rows)) + ";" +
         std::to_string(std::clamp(static_cast<int>(caret_x) / s.cell_w + 1, 1, s.cols)) + "H\x1b[?2026l";
  if (logging() && frames_ < 3) log("frame %d: %zu images, %zu bytes, %s", frames_, stats_.tiles, out.size(), term_.shared_memory() ? "shared memory" : "direct");
  ++frames_;
  stats_.bytes = out.size();
  return term_.write(out);
}

}  // namespace axtui
