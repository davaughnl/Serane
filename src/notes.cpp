// Collects notes and trims them to a byte budget, dropping the least important first.
#include "notes.hpp"

#include <algorithm>
#include <numeric>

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

std::string NoteSink::take(size_t budget, std::string_view suffix) {
  const size_t total = bytes();
  std::vector<Note> notes = std::move(notes_);
  clear();
  std::string out;
  auto join = [&out](const std::string& text) { out += (out.empty() ? "" : "\n") + text; };
  if (total <= budget) {
    for (const Note& note : notes) join(note.text);
    return out;
  }
  if (budget <= suffix.size()) return clip_text(std::string(suffix), budget);

  // Choose by importance, keeping the order added among notes of one kind.
  std::vector<size_t> order(notes.size());
  std::iota(order.begin(), order.end(), 0);
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return notes[a].kind < notes[b].kind; });
  const size_t room = budget - suffix.size();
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
  for (size_t i = 0; i < notes.size(); ++i)
    if (keep[i]) join(notes[i].text);
  return out + std::string(suffix);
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
