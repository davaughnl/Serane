#include "axtui/flow.hpp"

#include <algorithm>
#include <cmath>

namespace axtui {

namespace {

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

// Where a word may be broken: just after a hyphen, en dash or em dash with more of the word
// after it. Returns the end of the dash, or npos.
size_t next_dash(std::string_view w, size_t from) {
  for (size_t i = from; i < w.size(); ++i) {
    size_t end = 0;
    if (w[i] == '-') end = i + 1;
    else if (w.compare(i, 3, "\xE2\x80\x93") == 0 || w.compare(i, 3, "\xE2\x80\x94") == 0) end = i + 3;
    if (end && i > from && end < w.size()) return end;
    if (end) i = end - 1;
  }
  return std::string_view::npos;
}

struct Sums {
  double w = 0, y = 0, z = 0;  // width, stretch, shrink
};

class Breaker {
 public:
  Breaker(const Prepared& p, const Widths& width) : items_(p.items), width_(width) {
    sums_.resize(items_.size() + 1);
    for (size_t i = 0; i < items_.size(); ++i) {
      sums_[i + 1] = sums_[i];
      const Item& it = items_[i];
      if (it.type == Item::Type::Penalty) continue;
      sums_[i + 1].w += it.width;
      if (it.type == Item::Type::Glue) {
        sums_[i + 1].y += it.stretch;
        sums_[i + 1].z += it.shrink;
      }
    }
  }

  bool can_break(size_t b) const {
    const Item& it = items_[b];
    if (it.type == Item::Type::Penalty) return it.penalty < 10000;
    // Not at the glue that ends the paragraph: the forced break right after it is the one to take.
    return it.type == Item::Type::Glue && b > 0 && items_[b - 1].type == Item::Type::Box &&
           !(b + 1 < items_.size() && forced(b + 1));
  }
  bool forced(size_t b) const { return items_[b].type == Item::Type::Penalty && items_[b].penalty <= kForced; }

  // Where the next line starts after a break at `b`: spaces and unused breaks are dropped.
  size_t after(size_t b) const {
    size_t s = b + 1;
    while (s < items_.size() && items_[s].type != Item::Type::Box && !forced(s)) ++s;
    return s;
  }

  LaidLine line(size_t from, size_t to, float width) const {
    LaidLine l;
    l.from = from;
    l.to = to;
    l.width = width;
    l.natural = static_cast<float>(sums_[to].w - sums_[from].w);
    if (items_[to].type == Item::Type::Penalty) l.natural += items_[to].width;
    l.last = forced(to);
    const double st = sums_[to].y - sums_[from].y, sh = sums_[to].z - sums_[from].z;
    if (l.natural < width) l.ratio = st > 0 ? static_cast<float>((width - l.natural) / st) : 0;
    else if (l.natural > width) l.ratio = sh > 0 ? static_cast<float>(std::max(-1.0, (width - l.natural) / sh)) : 0;
    return l;
  }

  std::vector<LaidLine> greedy() const {
    std::vector<LaidLine> out;
    const size_t n = items_.size();
    size_t start = 0;
    while (start < n) {
      const float w = width_(static_cast<int>(out.size()));
      long best = -1;
      for (size_t b = start; b < n; ++b) {
        if (!can_break(b)) continue;
        double nat = sums_[b].w - sums_[start].w;
        if (items_[b].type == Item::Type::Penalty) nat += items_[b].width;
        if (nat > w + 0.01 && best >= 0) break;
        best = static_cast<long>(b);
        if (forced(b) || nat > w) break;
      }
      if (best < 0) break;
      out.push_back(line(start, static_cast<size_t>(best), w));
      if (forced(static_cast<size_t>(best))) break;
      start = after(static_cast<size_t>(best));
    }
    return out;
  }

  // Knuth and Plass: the breaks with the lowest total cost over the whole paragraph. Returns
  // nothing if no set of breaks keeps every line within `tolerance`.
  std::vector<LaidLine> optimal(double tolerance) const {
    struct Node {
      size_t pos, start;  // the break, and where the line after it starts
      int line, fitness;
      double demerits;
      int prev;
      bool flagged;
    };
    std::vector<Node> nodes{{0, 0, 0, 1, 0, -1, false}};
    std::vector<int> active{0};
    const size_t n = items_.size();
    long end = -1;
    for (size_t b = 0; b < n; ++b) {
      if (!can_break(b)) continue;
      const Item& it = items_[b];
      const bool must = forced(b);
      struct Candidate {
        int line, fitness;
        double demerits;
        int from;
      };
      std::vector<Candidate> best;
      for (size_t k = 0; k < active.size();) {
        const Node& a = nodes[static_cast<size_t>(active[k])];
        const double width = width_(a.line);
        double nat = sums_[b].w - sums_[a.start].w;
        if (it.type == Item::Type::Penalty) nat += it.width;
        double r = 0;
        if (nat < width) {
          const double st = sums_[b].y - sums_[a.start].y;
          r = st > 0 ? (width - nat) / st : 1e9;
        } else if (nat > width) {
          const double sh = sums_[b].z - sums_[a.start].z;
          r = sh > 0 ? (width - nat) / sh : -1e9;
        }
        if (r >= -1 && r <= tolerance) {
          const double bad = 100 * std::pow(std::fabs(r), 3);
          const double pen = it.type == Item::Type::Penalty ? it.penalty : 0;
          double d = (10 + bad) * (10 + bad);
          if (!must) d += pen >= 0 ? pen * pen : -pen * pen;
          if (it.flagged && a.flagged) d += 3000;
          const int fit = r < -0.5 ? 0 : r <= 0.5 ? 1 : r <= 1 ? 2 : 3;
          if (std::abs(fit - a.fitness) > 1) d += 3000;
          d += a.demerits;
          auto same = std::find_if(best.begin(), best.end(),
                                   [&](const Candidate& c) { return c.line == a.line + 1 && c.fitness == fit; });
          if (same == best.end()) best.push_back({a.line + 1, fit, d, active[k]});
          else if (d < same->demerits) *same = {a.line + 1, fit, d, active[k]};
        }
        if (r < -1 || must) active.erase(active.begin() + static_cast<long>(k));
        else ++k;
      }
      for (const Candidate& c : best) {
        nodes.push_back({b, after(b), c.line, c.fitness, c.demerits, c.from, it.flagged});
        active.push_back(static_cast<int>(nodes.size() - 1));
      }
      if (active.empty()) return {};
      if (must) {
        end = static_cast<long>(b);
        break;
      }
    }
    if (end < 0) return {};
    int pick = -1;
    for (int i : active)
      if (nodes[static_cast<size_t>(i)].pos == static_cast<size_t>(end) &&
          (pick < 0 || nodes[static_cast<size_t>(i)].demerits < nodes[static_cast<size_t>(pick)].demerits))
        pick = i;
    if (pick < 0) return {};
    std::vector<LaidLine> out;
    for (int i = pick; nodes[static_cast<size_t>(i)].prev >= 0; i = nodes[static_cast<size_t>(i)].prev) {
      const Node& to = nodes[static_cast<size_t>(i)];
      const Node& from = nodes[static_cast<size_t>(to.prev)];
      out.push_back(line(from.start, to.pos, width_(from.line)));
    }
    std::reverse(out.begin(), out.end());
    return out;
  }

 private:
  const std::vector<Item>& items_;
  const Widths& width_;
  std::vector<Sums> sums_;
};

}  // namespace

Prepared prepare(const std::vector<Run>& runs, float indent) {
  Prepared p;
  auto& v = p.items;
  auto box = [&](std::string_view s, Face* f, Color c, float width) {
    Item it;
    it.text = std::string(s);
    it.face = f;
    it.color = c;
    it.width = width;
    v.push_back(std::move(it));
  };
  if (indent > 0) box("", nullptr, {}, indent);
  bool words = false, gap = false;
  Face* gap_face = nullptr;
  for (const Run& run : runs) {
    if (!run.face) continue;
    const std::string_view s = run.text;
    for (size_t i = 0; i < s.size();) {
      if (is_space(s[i])) {
        gap = true;
        gap_face = run.face;
        ++i;
        continue;
      }
      size_t j = i;
      while (j < s.size() && !is_space(s[j])) ++j;
      const std::string_view w = s.substr(i, j - i);
      if (gap && words) {
        Item g;
        g.type = Item::Type::Glue;
        g.width = gap_face->space();
        g.stretch = g.width * 0.5f;
        g.shrink = g.width * 0.33f;
        v.push_back(g);
      }
      gap = false;
      for (size_t k = 0; k < w.size();) {
        const size_t cut = next_dash(w, k);
        const size_t end = cut == std::string_view::npos ? w.size() : cut;
        box(w.substr(k, end - k), run.face, run.color, run.face->measure(w.substr(k, end - k)));
        if (end < w.size()) {
          Item pen;
          pen.type = Item::Type::Penalty;
          pen.penalty = 50;
          pen.flagged = true;
          v.push_back(pen);
        }
        k = end;
      }
      words = true;
      i = j;
    }
  }
  for (const Item& it : v)
    if (it.type != Item::Type::Penalty) p.natural += it.width;
  Item fill;
  fill.type = Item::Type::Glue;
  fill.stretch = 1e6f;
  v.push_back(fill);
  Item end;
  end.type = Item::Type::Penalty;
  end.penalty = kForced;
  v.push_back(end);
  return p;
}

std::vector<LaidLine> break_lines(const Prepared& p, const Widths& width, Justify how) {
  if (p.items.size() <= 2) return {};
  Breaker b(p, width);
  if (how == Justify::Optimal) {
    // Strict first, as TeX does; looser if no breaks are good enough; greedy if a word is too long for any line.
    for (double tolerance : {1.5, 4.0, 20.0})
      if (auto lines = b.optimal(tolerance); !lines.empty()) return lines;
  }
  auto lines = b.greedy();
  if (how == Justify::Ragged)
    for (LaidLine& l : lines) l.ratio = 0;
  return lines;
}

void place(const Prepared& p, const LaidLine& line, Justify how, const std::function<void(float, const Item&)>& f) {
  const bool stretch = how != Justify::Ragged && !line.last;
  float x = 0;
  for (size_t i = line.from; i < line.to && i < p.items.size(); ++i) {
    const Item& it = p.items[i];
    if (it.type == Item::Type::Box) {
      if (!it.text.empty()) f(x, it);
      x += it.width;
    } else if (it.type == Item::Type::Glue) {
      float w = it.width;
      if (stretch) w += line.ratio > 0 ? line.ratio * it.stretch : line.ratio * it.shrink;
      x += w;
    }
  }
}

float balanced_width(const Prepared& p, float max_width) {
  const auto count = [&](float w) { return break_lines(p, [w](int) { return w; }, Justify::Ragged).size(); };
  const size_t want = count(max_width);
  if (want <= 1) return std::min(max_width, p.natural + 1);
  float lo = p.natural / static_cast<float>(want), hi = max_width;
  for (int i = 0; i < 18 && hi - lo > 0.5f; ++i) {
    const float mid = (lo + hi) / 2;
    (count(mid) == want ? hi : lo) = mid;
  }
  return hi;
}

float looseness(const std::vector<LaidLine>& lines) {
  double sum = 0;
  int n = 0;
  for (const LaidLine& l : lines)
    if (!l.last) sum += std::fabs(l.ratio), ++n;
  return n ? static_cast<float>(sum / n) : 0;
}

}  // namespace axtui
