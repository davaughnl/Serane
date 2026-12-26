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

// Keeps the notes that fit in `room` bytes once joined by newlines, chosen by importance and by the order added
// among notes of one kind. The one that no longer fits is clipped, and nothing after it is kept.
template <class Notes>
std::vector<bool> fit(Notes& notes, size_t room) {
  std::vector<size_t> order(notes.size());
  std::iota(order.begin(), order.end(), 0);
  std::ranges::stable_sort(order, {}, [&](size_t i) { return notes[i].kind; });
  std::vector<bool> keep(notes.size(), false);
  size_t used = 0;
  for (const size_t i : order) {
    const size_t separator = used ? 1 : 0;
    if (used + separator >= room) break;
    std::string& text = notes[i].text;
    const size_t left = room - used - separator;
    keep[i] = true;
    if (text.size() > left) {
      text = clip_text(text, left);
      break;
    }
    used += separator + text.size();
  }
  return keep;
}

template <class Notes>
std::string joined(const Notes& notes, const std::vector<bool>& keep) {
  std::string out;
  for (size_t i = 0; i < notes.size(); ++i) {
    if (!keep[i]) continue;
    if (!out.empty()) out += '\n';
    out += notes[i].text;
  }
  return out;
}

}  // namespace

std::string NoteSink::take(size_t budget, std::string_view suffix) {
  const bool everything = bytes() <= budget;
  auto notes = std::move(notes_);
  clear();
  if (everything) return joined(notes, std::vector<bool>(notes.size(), true));
  if (budget <= suffix.size()) return clip_text(std::string(suffix), budget);
  const std::vector<bool> keep = fit(notes, budget - suffix.size());
  return joined(notes, keep).append(suffix);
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
