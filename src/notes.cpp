// Collects notes and trims them to a byte budget, dropping the least important first.
#include "notes.hpp"

#include <algorithm>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "tools.hpp"

namespace ax {

void NoteSink::add(NoteKind kind, std::string text, const std::string& key) {
  if (text.empty() || (!key.empty() && !keys_.insert(key).second)) return;
  notes_.push_back({kind, std::move(text)});
}

size_t NoteSink::bytes() const {
  if (notes_.empty()) return 0;
  return std::accumulate(notes_.begin(), notes_.end(), notes_.size() - 1,
                         [](size_t sum, const Note& note) { return sum + note.text.size(); });
}

void NoteSink::clear() {
  notes_.clear();
  keys_.clear();
}

namespace {

void join(std::string& out, const std::string& text) { out += (out.empty() ? "" : "\n") + text; }

// The notes that fit in `room` bytes once joined, chosen by importance and by the order added among notes of
// one kind. The one that no longer fits is clipped. Returns which to keep.
template <class Notes>
std::vector<bool> fit(Notes& notes, size_t room) {
  std::vector<size_t> order(notes.size());
  std::iota(order.begin(), order.end(), 0);
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return notes[a].kind < notes[b].kind; });
  std::vector<bool> keep(notes.size(), false);
  size_t used = 0;
  for (size_t i : order) {
    const size_t separator = used ? 1 : 0;  // every kept note but one is joined by a newline
    if (used + separator >= room) break;
    const size_t left = room - used - separator;
    std::string& text = notes[i].text;
    keep[i] = true;
    if (text.size() > left) {
      text = clip_text(text, left);
      break;
    }
    used += separator + text.size();
  }
  return keep;
}

}  // namespace

std::string NoteSink::take(size_t budget, std::string_view suffix) {
  const bool everything = bytes() <= budget;
  auto notes = std::move(notes_);
  clear();
  if (!everything && budget <= suffix.size()) return clip_text(std::string(suffix), budget);
  const std::vector<bool> keep = everything ? std::vector<bool>(notes.size(), true) : fit(notes, budget - suffix.size());
  std::string out;
  for (size_t i = 0; i < notes.size(); ++i)
    if (keep[i]) join(out, notes[i].text);
  if (!everything) out += suffix;
  return out;
}

size_t NoteBudget::available(bool checks) const {
  if (checks) return remaining_;
  return remaining_ > kCheckReserve ? remaining_ - kCheckReserve : 0;
}

std::string NoteBudget::spend(NoteSink& notes, bool checks) {
  const size_t room = available(checks);
  if (notes.empty() || !room) {
    notes.clear();
    return "";
  }
  std::string out = notes.take(room, kSuffix);
  remaining_ -= std::min(out.size(), remaining_);
  return out;
}

}  // namespace ax
