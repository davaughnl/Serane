#include "axtui/input.hpp"

#include <cstdlib>

#include "axtui/text.hpp"

namespace axtui {

namespace {
constexpr size_t kMaxSequence = 8192;

Event key_event(Key k, int mods = 1) {
  Event e;
  e.key = k;
  const int m = mods - 1;
  e.shift = m & 1;
  e.alt = m & 2;
  e.ctrl = m & 4;
  return e;
}

Event char_event(char32_t c, int mods = 1) {
  Event e = key_event(Key::Char, mods);
  append_utf8(e.text, c);
  e.code = c;
  return e;
}

// Part `n` of a sequence, as "1:3" in "97;1:3u".
std::string_view part(std::string_view s, int n) {
  while (n-- > 0) {
    const size_t at = s.find(';');
    if (at == std::string_view::npos) return {};
    s.remove_prefix(at + 1);
  }
  return s.substr(0, s.find(';'));
}

bool is_release(std::string_view body) {
  const std::string_view mods = part(body, 1);
  const size_t at = mods.find(':');
  return at != std::string_view::npos && mods.substr(at + 1) == "3";
}

std::vector<int> numbers(std::string_view s) {
  std::vector<int> out;
  const std::string t(s);
  const char* p = t.c_str();
  while (*p) {
    char* end;
    long v = std::strtol(p, &end, 10);
    out.push_back(static_cast<int>(v));
    p = end;
    while (*p && *p != ';') ++p;  // skip sub-parameters such as ":1"
    if (*p) ++p;
  }
  return out;
}

Key tilde_key(int n) {
  switch (n) {
    case 1: case 7: return Key::Home;
    case 3: return Key::Delete;
    case 4: case 8: return Key::End;
    case 5: return Key::PageUp;
    case 6: return Key::PageDown;
    default: return Key::None;
  }
}

Key letter_key(char c) {
  switch (c) {
    case 'A': return Key::Up;
    case 'B': return Key::Down;
    case 'C': return Key::Right;
    case 'D': return Key::Left;
    case 'H': return Key::Home;
    case 'F': return Key::End;
    default: return Key::None;
  }
}

Event plain(unsigned char c) {
  if (c == '\r') return key_event(Key::Enter);
  if (c == '\n') return key_event(Key::Enter, 2);  // Ctrl-J adds a line, like Shift-Enter
  if (c == '\t') return key_event(Key::Tab);
  if (c == 0x7F || c == 8) return key_event(Key::Backspace);
  if (c == 0) return char_event(' ', 5);
  if (c < 27) return char_event('a' + c - 1, 5);
  return char_event(c + 64, 5);
}
}  // namespace

size_t InputParser::parse(std::string_view s, std::vector<Event>& out) {
  const auto c = static_cast<unsigned char>(s[0]);
  if (c != 0x1B) {
    if (c < 0x20 || c == 0x7F) {
      out.push_back(plain(c));
      return 1;
    }
    const size_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 ? 2 : 1;
    if (s.size() < need) {
      bool partial = true;
      for (size_t k = 1; k < s.size(); ++k) partial = partial && (static_cast<unsigned char>(s[k]) & 0xC0) == 0x80;
      if (partial) return 0;
    }
    size_t i = 0;
    char32_t ch = decode(s, i);
    out.push_back(char_event(ch));
    return i;
  }
  if (s.size() == 1) return 0;
  const char kind = s[1];
  if (kind == '_' || kind == ']' || kind == 'P' || kind == '^') {  // a reply, up to ST (or BEL)
    for (size_t i = 2; i < s.size(); ++i) {
      const bool bel = s[i] == 7 && kind == ']';
      if (bel || (s[i] == 0x1B && i + 1 < s.size() && s[i + 1] == '\\')) {
        Event e;
        e.type = Event::Type::Reply;
        e.text = s.substr(1, i - 1);
        out.push_back(e);
        return i + (bel ? 1 : 2);
      }
    }
    return s.size() > kMaxSequence ? s.size() : 0;
  }
  if (kind == 'O') {
    if (s.size() < 3) return 0;
    if (Key k = letter_key(s[2]); k != Key::None) out.push_back(key_event(k));
    return 3;
  }
  if (kind == '[') {
    size_t end = 2;
    while (end < s.size() && !(s[end] >= 0x40 && s[end] <= 0x7E)) {
      if (static_cast<unsigned char>(s[end]) < 0x20) return end;  // not a sequence after all
      ++end;
    }
    if (end == s.size()) return end > kMaxSequence ? end : 0;
    const char final = s[end];
    const std::string_view body = s.substr(2, end - 2);
    const size_t used = end + 1;
    if (!body.empty() && body[0] == '<' && (final == 'M' || final == 'm')) {
      auto n = numbers(body.substr(1));
      if (n.size() < 3) return used;
      Event e;
      e.type = Event::Type::Mouse;
      e.x = static_cast<float>(n[1]);
      e.y = static_cast<float>(n[2]);
      e.shift = n[0] & 4;
      e.alt = n[0] & 8;
      e.ctrl = n[0] & 16;
      e.button = n[0] & 3;
      if (n[0] & 64) e.mouse = e.button == 0 ? Event::Mouse::WheelUp : e.button == 1 ? Event::Mouse::WheelDown : Event::Mouse::WheelOther;
      else if (final == 'm') e.mouse = Event::Mouse::Release;
      else if (n[0] & 32) e.mouse = e.button == 3 ? Event::Mouse::Move : Event::Mouse::Drag;
      else e.mouse = Event::Mouse::Press;
      out.push_back(e);
      return used;
    }
    auto n = numbers(body);
    const int mods = n.size() > 1 && n[1] > 0 ? n[1] : 1;
    const size_t first = out.size();
    if (!body.empty() && body[0] == '?') {
      Event e;
      e.type = Event::Type::Reply;
      e.text = s.substr(1, end);
      out.push_back(e);
    } else if (final == '~' && !n.empty() && n[0] == 200) {
      pasting_ = true;
      paste_.clear();
    } else if (final == '~' && !n.empty()) {
      if (n[0] == 27 && n.size() > 2 && n[2] == 13) out.push_back(key_event(Key::Enter, mods));
      else if (Key k = tilde_key(n[0]); k != Key::None) out.push_back(key_event(k, mods));
    } else if (final == 'u' && !n.empty()) {  // kitty keyboard protocol
      switch (n[0]) {
        case 13: case 57414: out.push_back(key_event(Key::Enter, mods)); break;
        case 27: out.push_back(key_event(Key::Escape, mods)); break;
        case 9: out.push_back(key_event(Key::Tab, mods)); break;
        case 8: case 127: out.push_back(key_event(Key::Backspace, mods)); break;
        default:
          if ((n[0] < 32 && n[0] != 0) || (n[0] >= 57344 && n[0] < 63744)) break;  // keys such as Caps Lock
          Event e = char_event(static_cast<char32_t>(n[0]), mods);
          const std::string text(part(body, 2));  // what it types, as "72:105"
          if (!text.empty() && !e.ctrl && !e.alt) {
            e.text.clear();
            for (const char* p = text.c_str(); *p;) {
              char* end;
              const long c = std::strtol(p, &end, 10);
              if (end == p) break;
              if (c >= 32) append_utf8(e.text, static_cast<char32_t>(c));
              p = *end == ':' ? end + 1 : end;
            }
          }
          if (n[0] != 0 || !text.empty()) out.push_back(e);
      }
    } else if ((final == 'I' || final == 'O') && body.empty()) {
      Event e;
      e.type = Event::Type::Focus;
      e.focused = final == 'I';
      out.push_back(e);
    } else if (final == 'Z') {
      out.push_back(key_event(Key::Tab, 2));
    } else if (final == 't' || final == 'R') {
      Event e;
      e.type = Event::Type::Reply;
      e.text = s.substr(1, end);
      out.push_back(e);
    } else if (Key k = letter_key(final); k != Key::None) {
      out.push_back(key_event(k, mods));
    }
    for (size_t i = first; i < out.size(); ++i) out[i].release = out[i].type == Event::Type::Key && is_release(body);
    return used;
  }
  if (kind == 0x1B) {
    out.push_back(key_event(Key::Escape));
    return 1;
  }
  // Escape before another key means Alt.
  const size_t before = out.size();
  const size_t used = parse(s.substr(1), out);
  if (!used) return 0;
  for (size_t i = before; i < out.size(); ++i) out[i].alt = true;
  return used + 1;
}

void InputParser::feed(std::string_view bytes, std::vector<Event>& out) {
  buf_ += bytes;
  static const std::string kEnd = "\x1b[201~";
  for (;;) {
    if (pasting_) {
      const size_t end = buf_.find(kEnd);
      if (end == std::string::npos) {
        // Keep what might be the start of the end marker.
        const size_t keep = std::min(buf_.size(), kEnd.size() - 1);
        paste_.append(buf_, 0, buf_.size() - keep);
        buf_.erase(0, buf_.size() - keep);
        return;
      }
      Event e;
      e.type = Event::Type::Paste;
      e.text = paste_ + buf_.substr(0, end);
      paste_.clear();
      buf_.erase(0, end + kEnd.size());
      pasting_ = false;
      out.push_back(std::move(e));
      continue;
    }
    size_t pos = 0;
    while (pos < buf_.size() && !pasting_) {
      const size_t used = parse(std::string_view(buf_).substr(pos), out);
      if (!used) break;
      pos += used;
    }
    buf_.erase(0, pos);
    if (!pasting_) return;
  }
}

void InputParser::flush(std::vector<Event>& out) {
  if (!waiting()) return;
  std::string rest;
  rest.swap(buf_);
  if (rest[0] != 0x1B) return;  // half of a character
  out.push_back(key_event(Key::Escape));
  // "Escape, [" typed by hand: keep the second key. A longer piece is a broken sequence.
  if (rest.size() == 2) feed(rest.substr(1), out);
}

}  // namespace axtui
