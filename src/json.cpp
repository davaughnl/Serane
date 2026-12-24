#include "json.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace ax::json {

namespace {
const Value kNull;
const std::string kEmptyStr;
const Array kEmptyArr;
const Object kEmptyObj;
}  // namespace

const std::string& Value::as_str() const { return is_string() ? s_ : kEmptyStr; }

std::string& Value::str_mut() {
  if (!is_string()) {
    *this = Value(std::string());
  }
  return s_;
}

const Array& Value::items() const { return is_array() ? arr_ : kEmptyArr; }

Array& Value::items_mut() {
  if (!is_array()) *this = Value(Array{});
  return arr_;
}

const Object& Value::members() const { return is_object() ? obj_ : kEmptyObj; }

const Value* Value::find(std::string_view key) const {
  if (!is_object()) return nullptr;
  for (const auto& [k, v] : obj_)
    if (k == key) return &v;
  return nullptr;
}

Value* Value::find(std::string_view key) {
  if (!is_object()) return nullptr;
  for (auto& [k, v] : obj_)
    if (k == key) return &v;
  return nullptr;
}

const Value& Value::operator[](std::string_view key) const {
  const Value* v = find(key);
  return v ? *v : kNull;
}

const Value& Value::at(size_t i) const {
  return (is_array() && i < arr_.size()) ? arr_[i] : kNull;
}

Value& Value::set(std::string_view key, Value v) {
  if (!is_object()) *this = Value(Object{});
  for (auto& [k, existing] : obj_) {
    if (k == key) {
      existing = std::move(v);
      return existing;
    }
  }
  obj_.emplace_back(std::string(key), std::move(v));
  return obj_.back().second;
}

void Value::push(Value v) { items_mut().push_back(std::move(v)); }

size_t Value::size() const {
  if (is_array()) return arr_.size();
  if (is_object()) return obj_.size();
  return 0;
}

// ---------------------------------------------------------------- output

void escape_to(std::string& out, std::string_view s) {
  static const char* hex = "0123456789abcdef";
  out.push_back('"');
  const size_t n = s.size();
  size_t i = 0;
  while (i < n) {
    // Fast path: copy a run of plain printable ASCII.
    size_t j = i;
    while (j < n) {
      unsigned char c = static_cast<unsigned char>(s[j]);
      if (c < 0x20 || c == '"' || c == '\\' || c >= 0x80) break;
      ++j;
    }
    out.append(s.data() + i, j - i);
    i = j;
    if (i >= n) break;

    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
      switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        default:
          out += "\\u00";
          out.push_back(hex[c >> 4]);
          out.push_back(hex[c & 0xF]);
      }
      ++i;
      continue;
    }

    // Validate one UTF-8 sequence (rejects overlongs and surrogates).
    size_t len = 0;
    unsigned char lo = 0x80, hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) {
      len = 2;
    } else if (c >= 0xE0 && c <= 0xEF) {
      len = 3;
      if (c == 0xE0) lo = 0xA0;
      if (c == 0xED) hi = 0x9F;
    } else if (c >= 0xF0 && c <= 0xF4) {
      len = 4;
      if (c == 0xF0) lo = 0x90;
      if (c == 0xF4) hi = 0x8F;
    }
    bool ok = len > 0 && i + len <= n;
    for (size_t k = 1; ok && k < len; ++k) {
      unsigned char cc = static_cast<unsigned char>(s[i + k]);
      unsigned char l = (k == 1) ? lo : 0x80, h = (k == 1) ? hi : 0xBF;
      if (cc < l || cc > h) ok = false;
    }
    if (ok) {
      out.append(s.data() + i, len);
      i += len;
    } else {
      out += "\xEF\xBF\xBD";
      ++i;
    }
  }
  out.push_back('"');
}

void Value::dump_to(std::string& out) const {
  switch (type_) {
    case Type::Null: out += "null"; break;
    case Type::Bool: out += b_ ? "true" : "false"; break;
    case Type::Number: {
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
    }
    case Type::String: escape_to(out, s_); break;
    case Type::Array: {
      out.push_back('[');
      for (size_t i = 0; i < arr_.size(); ++i) {
        if (i) out.push_back(',');
        arr_[i].dump_to(out);
      }
      out.push_back(']');
      break;
    }
    case Type::Object: {
      out.push_back('{');
      bool first = true;
      for (const auto& [k, v] : obj_) {
        if (!first) out.push_back(',');
        first = false;
        escape_to(out, k);
        out.push_back(':');
        v.dump_to(out);
      }
      out.push_back('}');
      break;
    }
  }
}

std::string Value::dump() const {
  std::string out;
  dump_to(out);
  return out;
}

// ---------------------------------------------------------------- parsing

namespace {

void append_utf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

bool is_digit(char c) { return c >= '0' && c <= '9'; }

struct Parser {
  std::string_view s;
  size_t i = 0;
  int depth = 0;

  [[noreturn]] void fail(const char* msg) {
    throw ParseError(std::string(msg) + " at offset " + std::to_string(i));
  }

  void ws() {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) ++i;
  }

  Value value() {
    ws();
    if (i >= s.size()) fail("unexpected end of input");
    char c = s[i];
    switch (c) {
      case '{': return object();
      case '[': return array();
      case '"': return Value(string());
      case 't': literal("true"); return Value(true);
      case 'f': literal("false"); return Value(false);
      case 'n': literal("null"); return Value();
      default:
        if (c == '-' || is_digit(c)) return number();
        fail("unexpected character");
    }
  }

  void literal(std::string_view w) {
    if (s.substr(i, w.size()) != w) fail("invalid literal");
    i += w.size();
  }

  Value number() {
    size_t start = i;
    if (s[i] == '-') ++i;
    if (i >= s.size()) fail("invalid number");
    if (s[i] == '0') {
      ++i;
    } else if (is_digit(s[i])) {
      while (i < s.size() && is_digit(s[i])) ++i;
    } else {
      fail("invalid number");
    }
    if (i < s.size() && s[i] == '.') {
      ++i;
      if (i >= s.size() || !is_digit(s[i])) fail("invalid number");
      while (i < s.size() && is_digit(s[i])) ++i;
    }
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
      ++i;
      if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
      if (i >= s.size() || !is_digit(s[i])) fail("invalid number");
      while (i < s.size() && is_digit(s[i])) ++i;
    }
    std::string tmp(s.substr(start, i - start));
    return Value(std::strtod(tmp.c_str(), nullptr));
  }

  uint32_t hex4() {
    if (i + 4 > s.size()) fail("truncated \\u escape");
    uint32_t v = 0;
    for (int k = 0; k < 4; ++k) {
      char c = s[i++];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= c - '0';
      else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
      else fail("invalid \\u escape");
    }
    return v;
  }

  std::string string() {
    ++i;  // opening quote
    std::string out;
    for (;;) {
      size_t j = i;
      while (j < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[j]);
        if (c == '"' || c == '\\' || c < 0x20) break;
        ++j;
      }
      out.append(s.data() + i, j - i);
      i = j;
      if (i >= s.size()) fail("unterminated string");
      unsigned char c = static_cast<unsigned char>(s[i++]);
      if (c == '"') return out;
      if (c < 0x20) {
        --i;
        fail("control character in string");
      }
      // backslash escape
      if (i >= s.size()) fail("unterminated escape");
      char e = s[i++];
      switch (e) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u': {
          uint32_t cp = hex4();
          if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (i + 1 < s.size() && s[i] == '\\' && s[i + 1] == 'u') {
              size_t save = i;
              i += 2;
              uint32_t lo = hex4();
              if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
              } else {
                i = save;
                cp = 0xFFFD;
              }
            } else {
              cp = 0xFFFD;
            }
          } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            cp = 0xFFFD;
          }
          append_utf8(out, cp);
          break;
        }
        default: fail("invalid escape");
      }
    }
  }

  Value array() {
    if (++depth > 512) fail("nesting too deep");
    ++i;
    Array a;
    ws();
    if (i < s.size() && s[i] == ']') {
      ++i;
      --depth;
      return Value(std::move(a));
    }
    for (;;) {
      a.push_back(value());
      ws();
      if (i >= s.size()) fail("unterminated array");
      if (s[i] == ',') { ++i; continue; }
      if (s[i] == ']') { ++i; break; }
      fail("expected ',' or ']'");
    }
    --depth;
    return Value(std::move(a));
  }

  Value object() {
    if (++depth > 512) fail("nesting too deep");
    ++i;
    Object o;
    ws();
    if (i < s.size() && s[i] == '}') {
      ++i;
      --depth;
      return Value(std::move(o));
    }
    for (;;) {
      ws();
      if (i >= s.size() || s[i] != '"') fail("expected object key");
      std::string key = string();
      ws();
      if (i >= s.size() || s[i] != ':') fail("expected ':'");
      ++i;
      Value v = value();
      o.emplace_back(std::move(key), std::move(v));
      ws();
      if (i >= s.size()) fail("unterminated object");
      if (s[i] == ',') { ++i; continue; }
      if (s[i] == '}') { ++i; break; }
      fail("expected ',' or '}'");
    }
    --depth;
    return Value(std::move(o));
  }
};

}  // namespace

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
