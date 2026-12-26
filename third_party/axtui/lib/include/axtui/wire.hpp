// Drawing mode's messages: JSON objects, one per line (see docs/drawing-mode.md). Just enough JSON for that,
// with no dependencies, so the host (any OS) and the library share it as one header.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace axtui::wire {

struct Value {
  enum class Kind { Null, Bool, Number, String, Array, Object };
  Kind kind = Kind::Null;
  bool b = false;
  double n = 0;
  std::string s;
  std::vector<Value> items;                           // Array
  std::vector<std::pair<std::string, Value>> fields;  // Object, in order

  Value() = default;
  Value(bool v) : kind(Kind::Bool), b(v) {}
  Value(int v) : kind(Kind::Number), n(v) {}
  Value(int64_t v) : kind(Kind::Number), n(static_cast<double>(v)) {}
  Value(uint64_t v) : kind(Kind::Number), n(static_cast<double>(v)) {}
  Value(uint32_t v) : kind(Kind::Number), n(v) {}
  Value(double v) : kind(Kind::Number), n(v) {}
  Value(float v) : kind(Kind::Number), n(v) {}
  Value(const char* v) : kind(Kind::String), s(v) {}
  Value(std::string v) : kind(Kind::String), s(std::move(v)) {}
  static Value array(std::vector<Value> v = {}) {
    Value a;
    a.kind = Kind::Array;
    a.items = std::move(v);
    return a;
  }
  static Value object() {
    Value o;
    o.kind = Kind::Object;
    return o;
  }

  // A message: an object with its type in "t".
  static Value message(const char* type) {
    Value o = object();
    o.set("t", type);
    return o;
  }
  Value& set(std::string key, Value v) {
    fields.emplace_back(std::move(key), std::move(v));
    return *this;
  }

  const Value* get(std::string_view key) const {
    for (const auto& [k, v] : fields)
      if (k == key) return &v;
    return nullptr;
  }
  std::string str(std::string_view key, std::string fallback = {}) const {
    const Value* v = get(key);
    return v && v->kind == Kind::String ? v->s : fallback;
  }
  double num(std::string_view key, double fallback = 0) const {
    const Value* v = get(key);
    return v && v->kind == Kind::Number ? v->n : fallback;
  }
  bool flag(std::string_view key, bool fallback = false) const {
    const Value* v = get(key);
    return v && v->kind == Kind::Bool ? v->b : fallback;
  }
  std::string type() const { return str("t"); }
  // Whether a list of strings (such as "mods") holds this one.
  bool has(std::string_view key, std::string_view item) const {
    const Value* v = get(key);
    if (!v || v->kind != Kind::Array) return false;
    for (const auto& i : v->items)
      if (i.kind == Kind::String && i.s == item) return true;
    return false;
  }
};

namespace detail {
inline void dump_string(std::string& out, const std::string& s) {
  out += '"';
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char b[8];
          std::snprintf(b, sizeof b, "\\u%04x", c);
          out += b;
        } else {
          out += static_cast<char>(c);
        }
    }
  }
  out += '"';
}

inline void dump(std::string& out, const Value& v) {
  switch (v.kind) {
    case Value::Kind::Null: out += "null"; break;
    case Value::Kind::Bool: out += v.b ? "true" : "false"; break;
    case Value::Kind::Number: {
      if (!std::isfinite(v.n)) {
        out += "0";
      } else if (v.n == std::floor(v.n) && std::fabs(v.n) < 9e15) {
        out += std::to_string(static_cast<int64_t>(v.n));
      } else {
        char b[32];
        std::snprintf(b, sizeof b, "%.6g", v.n);
        out += b;
      }
      break;
    }
    case Value::Kind::String: dump_string(out, v.s); break;
    case Value::Kind::Array:
      out += '[';
      for (size_t i = 0; i < v.items.size(); ++i) {
        if (i) out += ',';
        dump(out, v.items[i]);
      }
      out += ']';
      break;
    case Value::Kind::Object:
      out += '{';
      for (size_t i = 0; i < v.fields.size(); ++i) {
        if (i) out += ',';
        dump_string(out, v.fields[i].first);
        out += ':';
        dump(out, v.fields[i].second);
      }
      out += '}';
      break;
  }
}

struct Parser {
  std::string_view s;
  size_t i = 0;
  int depth = 0;

  void space() {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
  }
  bool literal(std::string_view word) {
    if (s.substr(i, word.size()) != word) return false;
    i += word.size();
    return true;
  }
  static void utf8(std::string& out, uint32_t c) {
    if (c < 0x80) out += static_cast<char>(c);
    else if (c < 0x800) out += static_cast<char>(0xc0 | (c >> 6)), out += static_cast<char>(0x80 | (c & 0x3f));
    else if (c < 0x10000)
      out += static_cast<char>(0xe0 | (c >> 12)), out += static_cast<char>(0x80 | ((c >> 6) & 0x3f)), out += static_cast<char>(0x80 | (c & 0x3f));
    else
      out += static_cast<char>(0xf0 | (c >> 18)), out += static_cast<char>(0x80 | ((c >> 12) & 0x3f)),
          out += static_cast<char>(0x80 | ((c >> 6) & 0x3f)), out += static_cast<char>(0x80 | (c & 0x3f));
  }
  bool hex4(uint32_t& out) {
    if (i + 4 > s.size()) return false;
    out = 0;
    for (int k = 0; k < 4; ++k) {
      const char c = s[i++];
      out <<= 4;
      if (c >= '0' && c <= '9') out |= static_cast<uint32_t>(c - '0');
      else if (c >= 'a' && c <= 'f') out |= static_cast<uint32_t>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') out |= static_cast<uint32_t>(c - 'A' + 10);
      else return false;
    }
    return true;
  }
  bool string(std::string& out) {
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    while (i < s.size()) {
      const char c = s[i++];
      if (c == '"') return true;
      if (c != '\\') {
        out += c;
        continue;
      }
      if (i >= s.size()) return false;
      const char e = s[i++];
      switch (e) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'u': {
          uint32_t c1 = 0;
          if (!hex4(c1)) return false;
          if (c1 >= 0xd800 && c1 < 0xdc00 && s.substr(i, 2) == "\\u") {  // a surrogate pair
            i += 2;
            uint32_t c2 = 0;
            if (!hex4(c2) || c2 < 0xdc00 || c2 >= 0xe000) return false;
            c1 = 0x10000 + ((c1 - 0xd800) << 10) + (c2 - 0xdc00);
          } else if (c1 >= 0xd800 && c1 < 0xe000) {
            c1 = 0xfffd;
          }
          utf8(out, c1);
          break;
        }
        default: return false;
      }
    }
    return false;
  }
  bool number(double& out) {
    const size_t start = i;
    if (i < s.size() && s[i] == '-') ++i;
    while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.' || s[i] == 'e' || s[i] == 'E' || s[i] == '+' || s[i] == '-')) ++i;
    if (i == start) return false;
    const std::string text(s.substr(start, i - start));
    char* end = nullptr;
    out = std::strtod(text.c_str(), &end);
    return end && *end == 0;
  }
  bool value(Value& v) {
    if (++depth > 32) return false;
    space();
    if (i >= s.size()) return false;
    bool ok = true;
    const char c = s[i];
    if (c == '{') {
      v = Value::object();
      ++i;
      space();
      if (i < s.size() && s[i] == '}') ++i;
      else
        for (;;) {
          space();
          std::string key;
          Value item;
          if (!string(key)) return false;
          space();
          if (i >= s.size() || s[i++] != ':') return false;
          if (!value(item)) return false;
          v.fields.emplace_back(std::move(key), std::move(item));
          space();
          if (i < s.size() && s[i] == ',') { ++i; continue; }
          if (i < s.size() && s[i] == '}') { ++i; break; }
          return false;
        }
    } else if (c == '[') {
      v = Value::array();
      ++i;
      space();
      if (i < s.size() && s[i] == ']') ++i;
      else
        for (;;) {
          Value item;
          if (!value(item)) return false;
          v.items.push_back(std::move(item));
          space();
          if (i < s.size() && s[i] == ',') { ++i; continue; }
          if (i < s.size() && s[i] == ']') { ++i; break; }
          return false;
        }
    } else if (c == '"') {
      v = Value(std::string());
      ok = string(v.s);
    } else if (literal("true")) {
      v = Value(true);
    } else if (literal("false")) {
      v = Value(false);
    } else if (literal("null")) {
      v = Value();
    } else {
      v.kind = Value::Kind::Number;
      ok = number(v.n);
    }
    --depth;
    return ok;
  }
};
}  // namespace detail

// One line, without its "\n".
inline std::string dump(const Value& v) {
  std::string out;
  detail::dump(out, v);
  return out;
}

// Parses one JSON value. Returns false for anything malformed, or with text after it.
inline bool parse(std::string_view text, Value& out) {
  detail::Parser p{text};
  if (!p.value(out)) return false;
  p.space();
  return p.i == text.size();
}

// Collects bytes from a stream and gives back complete lines. A line longer than `limit`
// is dropped, so a misbehaving peer can't make it grow without end.
class Lines {
 public:
  explicit Lines(size_t limit = 16 << 20) : limit_(limit) {}
  void feed(const char* data, size_t len) { buf_.append(data, len); }
  bool next(std::string& line) {
    for (;;) {
      const size_t nl = buf_.find('\n', scan_);
      if (nl == std::string::npos) {
        scan_ = buf_.size();
        if (buf_.size() > limit_) buf_.clear(), scan_ = 0, skipping_ = true;
        return false;
      }
      const bool skip = skipping_;
      skipping_ = false;
      line.assign(buf_, 0, nl);
      buf_.erase(0, nl + 1);
      scan_ = 0;
      if (!skip) return true;
    }
  }

 private:
  std::string buf_;
  size_t scan_ = 0, limit_;
  bool skipping_ = false;
};

}  // namespace axtui::wire
