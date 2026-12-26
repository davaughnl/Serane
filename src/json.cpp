#include "json.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace ax::json {
namespace {

const Value kNull;
const std::string kNoString;
const Array kNoItems;
const Object kNoMembers;

bool continuation_in(char c, unsigned lo, unsigned hi) {
  const unsigned u = static_cast<unsigned char>(c);
  return u >= lo && u <= hi;
}

// The length of the UTF-8 sequence of two to four bytes at the start of `s`, or 0 if there is no valid one
// (overlong forms and surrogates aren't).
size_t utf8_length(std::string_view s) {
  const unsigned char first = static_cast<unsigned char>(s[0]);
  const size_t length = first < 0xC2 || first > 0xF4 ? 0 : first < 0xE0 ? 2 : first < 0xF0 ? 3 : 4;
  if (!length || length > s.size()) return 0;
  // Some lead bytes narrow the range of the second one.
  const unsigned lo = first == 0xE0 ? 0xA0 : first == 0xF0 ? 0x90 : 0x80;
  const unsigned hi = first == 0xED ? 0x9F : first == 0xF4 ? 0x8F : 0xBF;
  if (!continuation_in(s[1], lo, hi)) return 0;
  for (size_t k = 2; k < length; ++k)
    if (!continuation_in(s[k], 0x80, 0xBF)) return 0;
  return length;
}

void append_utf8(std::string& out, uint32_t cp) {
  const auto put = [&](uint32_t byte) { out.push_back(static_cast<char>(byte)); };
  const auto tail = [&](int shift) { put(0x80 | ((cp >> shift) & 0x3F)); };
  if (cp < 0x80) {
    put(cp);
  } else if (cp < 0x800) {
    put(0xC0 | (cp >> 6));
    tail(0);
  } else if (cp < 0x10000) {
    put(0xE0 | (cp >> 12));
    tail(6);
    tail(0);
  } else {
    put(0xF0 | (cp >> 18));
    tail(12);
    tail(6);
    tail(0);
  }
}

bool is_digit(char c) { return c >= '0' && c <= '9'; }

struct Parser {
  std::string_view s;
  size_t i = 0;
  int depth = 0;

  [[noreturn]] void fail(const char* message) { throw ParseError(std::string(message) + " at offset " + std::to_string(i)); }

  bool peek(char c) const { return i < s.size() && s[i] == c; }
  bool eat(char c) {
    if (!peek(c)) return false;
    ++i;
    return true;
  }
  void ws() {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) ++i;
  }

  Value value() {
    ws();
    if (i >= s.size()) fail("unexpected end of input");
    switch (s[i]) {
      case '{': return object();
      case '[': return array();
      case '"': return Value(string());
      case 't': literal("true"); return Value(true);
      case 'f': literal("false"); return Value(false);
      case 'n': literal("null"); return Value();
      default:
        if (s[i] != '-' && !is_digit(s[i])) fail("unexpected character");
        return number();
    }
  }

  void literal(std::string_view word) {
    if (s.substr(i, word.size()) != word) fail("invalid literal");
    i += word.size();
  }

  void digits() {
    if (i >= s.size() || !is_digit(s[i])) fail("invalid number");
    while (i < s.size() && is_digit(s[i])) ++i;
  }

  Value number() {
    const size_t start = i;
    eat('-');
    if (!eat('0')) digits();  // no leading zeros
    if (eat('.')) digits();
    if (eat('e') || eat('E')) {
      if (!eat('+')) eat('-');
      digits();
    }
    const std::string text(s.substr(start, i - start));
    return Value(std::strtod(text.c_str(), nullptr));
  }

  uint32_t hex4() {
    if (i + 4 > s.size()) fail("truncated \\u escape");
    uint32_t v = 0;
    for (int k = 0; k < 4; ++k) {
      const char c = s[i++];
      v <<= 4;
      if (is_digit(c)) v |= c - '0';
      else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
      else fail("invalid \\u escape");
    }
    return v;
  }

  // What follows "\u": one code point, from two escapes for a surrogate pair. A lone surrogate is U+FFFD.
  uint32_t code_point() {
    const uint32_t high = hex4();
    if (high < 0xD800 || high > 0xDFFF) return high;
    if (high <= 0xDBFF && s.substr(i, 2) == "\\u") {
      const size_t next = i;
      i += 2;
      const uint32_t low = hex4();
      if (low >= 0xDC00 && low <= 0xDFFF) return 0x10000 + ((high - 0xD800) << 10) + (low - 0xDC00);
      i = next;  // an escape of its own
    }
    return 0xFFFD;
  }

  std::string string() {
    ++i;  // opening quote
    std::string out;
    for (;;) {
      const size_t run = i;
      while (i < s.size() && s[i] != '"' && s[i] != '\\' && static_cast<unsigned char>(s[i]) >= 0x20) ++i;
      out.append(s.substr(run, i - run));
      if (i >= s.size()) fail("unterminated string");
      if (eat('"')) return out;
      if (!eat('\\')) fail("control character in string");
      if (i >= s.size()) fail("unterminated escape");
      const char escape = s[i++];
      if (escape == 'u') {
        append_utf8(out, code_point());
      } else {
        const size_t k = std::string_view("\"\\/bfnrt").find(escape);
        if (k == std::string_view::npos) fail("invalid escape");
        out.push_back("\"\\/\b\f\n\r\t"[k]);
      }
    }
  }

  // The comma-separated elements of an array or object, from its opening bracket to `close`.
  template <class Element>
  void elements(char close, const char* unterminated, const char* expected, Element element) {
    if (++depth > 512) fail("nesting too deep");
    ++i;
    ws();
    if (!eat(close)) {
      for (;;) {
        element();
        ws();
        if (i >= s.size()) fail(unterminated);
        if (eat(close)) break;
        if (!eat(',')) fail(expected);
      }
    }
    --depth;
  }

  Value array() {
    Array a;
    elements(']', "unterminated array", "expected ',' or ']'", [&] { a.push_back(value()); });
    return Value(std::move(a));
  }

  Value object() {
    Object o;
    elements('}', "unterminated object", "expected ',' or '}'", [&] {
      ws();
      if (!peek('"')) fail("expected object key");
      std::string key = string();
      ws();
      if (!eat(':')) fail("expected ':'");
      Value v = value();
      o.emplace_back(std::move(key), std::move(v));
    });
    return Value(std::move(o));
  }
};

}  // namespace

const std::string& Value::as_str() const { return is_string() ? s_ : kNoString; }

std::string& Value::str_mut() {
  if (!is_string()) *this = Value(std::string());
  return s_;
}

const Array& Value::items() const { return is_array() ? arr_ : kNoItems; }

Array& Value::items_mut() {
  if (!is_array()) *this = Value(Array{});
  return arr_;
}

const Object& Value::members() const { return is_object() ? obj_ : kNoMembers; }

const Value* Value::find(std::string_view key) const {
  for (const auto& [k, v] : members())
    if (k == key) return &v;
  return nullptr;
}

Value* Value::find(std::string_view key) { return const_cast<Value*>(std::as_const(*this).find(key)); }

const Value& Value::operator[](std::string_view key) const {
  const Value* v = find(key);
  return v ? *v : kNull;
}

const Value& Value::at(size_t i) const { return i < items().size() ? arr_[i] : kNull; }

Value& Value::set(std::string_view key, Value v) {
  if (!is_object()) *this = Value(Object{});
  if (Value* existing = find(key)) return *existing = std::move(v);
  return obj_.emplace_back(std::string(key), std::move(v)).second;
}

void Value::push(Value v) { items_mut().push_back(std::move(v)); }

size_t Value::size() const { return is_array() ? arr_.size() : members().size(); }

void escape_to(std::string& out, std::string_view s) {
  constexpr std::string_view hex = "0123456789abcdef";
  const auto plain = [](unsigned char c) { return c >= 0x20 && c < 0x80 && c != '"' && c != '\\'; };
  out.push_back('"');
  for (size_t i = 0; i < s.size();) {
    const size_t run = i;  // most text is copied as it is, a run at a time
    while (i < s.size() && plain(static_cast<unsigned char>(s[i]))) ++i;
    out.append(s.substr(run, i - run));
    if (i >= s.size()) break;
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c >= 0x80) {
      const size_t length = utf8_length(s.substr(i));
      if (length) out.append(s.substr(i, length));
      else out += "\xEF\xBF\xBD";
      i += length ? length : 1;
      continue;
    }
    if (const size_t k = std::string_view("\"\\\n\r\t\b\f").find(s[i]); k != std::string_view::npos) {
      out.push_back('\\');
      out.push_back("\"\\nrtbf"[k]);
    } else {
      out += "\\u00";
      out.push_back(hex[c >> 4]);
      out.push_back(hex[c & 0xF]);
    }
    ++i;
  }
  out.push_back('"');
}

void Value::dump_to(std::string& out) const {
  switch (type_) {
    case Type::Null: out += "null"; break;
    case Type::Bool: out += b_ ? "true" : "false"; break;
    case Type::Number:
      if (!std::isfinite(n_)) {
        out += "null";
      } else if (n_ == std::floor(n_) && std::fabs(n_) < 1e15) {
        out += std::to_string(static_cast<long long>(n_));
      } else {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%.17g", n_);
        out += buf;
      }
      break;
    case Type::String: escape_to(out, s_); break;
    case Type::Array:
      out.push_back('[');
      for (size_t i = 0; i < arr_.size(); ++i) {
        if (i) out.push_back(',');
        arr_[i].dump_to(out);
      }
      out.push_back(']');
      break;
    case Type::Object:
      out.push_back('{');
      for (size_t i = 0; i < obj_.size(); ++i) {
        if (i) out.push_back(',');
        escape_to(out, obj_[i].first);
        out.push_back(':');
        obj_[i].second.dump_to(out);
      }
      out.push_back('}');
      break;
  }
}

std::string Value::dump() const {
  std::string out;
  dump_to(out);
  return out;
}

Value parse(std::string_view text) {
  Parser p{text};
  Value v = p.value();
  p.ws();
  if (p.i != text.size()) p.fail("trailing characters");
  return v;
}

bool try_parse(std::string_view text, Value& out, std::string* err) {
  try {
    out = parse(text);
    return true;
  } catch (const ParseError& e) {
    if (err) *err = e.what();
    return false;
  }
}

}  // namespace ax::json
