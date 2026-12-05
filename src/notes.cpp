#include "notes.hpp"

#include <algorithm>
#include <numeric>

#include "tools.hpp"

namespace ax {

void NoteSink::add(NoteKind kind, std::string text, const std::string& key) {
  if (text.empty()) return;
  if (!key.empty() && !keys_.insert(key).second) return;
  notes_.push_back({kind, std::move(text)});
}

size_t NoteSink::bytes() const {
  size_t total = 0;
  for (const Note& note : notes_) total += note.text.size();
  return notes_.empty() ? 0 : total + notes_.size() - 1;
}

void NoteSink::clear() {
  notes_.clear();
  keys_.clear();
}

std::string NoteSink::take(size_t budget, std::string_view suffix) {
  std::vector<Note> notes = std::move(notes_);
  clear();
  std::string out;
  auto join = [&out](const std::string& text) { out += (out.empty() ? "" : "\n") + text; };
  size_t total = 0;
  for (const Note& note : notes) total += note.text.size();
  if (!notes.empty()) total += notes.size() - 1;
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
  std::vector<std::string> kept(notes.size());
  std::vector<bool> keep(notes.size(), false);
  size_t used = 0;
  for (size_t i : order) {
    const size_t separator = used ? 1 : 0;  // every kept note but one is joined by a newline
    if (used + separator >= room) break;
    const size_t left = room - used - separator;
    keep[i] = true;
    if (notes[i].text.size() <= left) {
      kept[i] = std::move(notes[i].text);
      used += separator + kept[i].size();
    } else {
      kept[i] = clip_text(notes[i].text, left);
      break;
    }
  }
  for (size_t i = 0; i < notes.size(); ++i)
    if (keep[i]) join(kept[i]);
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
