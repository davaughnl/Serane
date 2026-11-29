// Minimal, dependency-free JSON value with ordered objects.
// Key order is preserved on purpose: stable serialization keeps the prompt
// cache prefix byte-identical between requests.
#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace ax::json {

class Value;
using Array = std::vector<Value>;
using Member = std::pair<std::string, Value>;
using Object = std::vector<Member>;

struct ParseError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

class Value {
 public:
  enum class Type : uint8_t { Null, Bool, Number, String, Array, Object };

  Value() = default;
  Value(std::nullptr_t) {}
  Value(bool b) : type_(Type::Bool), b_(b) {}
  template <class T,
            std::enable_if_t<std::is_arithmetic_v<T> && !std::is_same_v<T, bool>, int> = 0>
  Value(T n) : type_(Type::Number), n_(static_cast<double>(n)) {}
  Value(const char* s) : type_(Type::String), s_(s) {}
  Value(std::string s) : type_(Type::String), s_(std::move(s)) {}
  Value(std::string_view s) : type_(Type::String), s_(s) {}
  Value(Array a) : type_(Type::Array), arr_(std::move(a)) {}
  Value(Object o) : type_(Type::Object), obj_(std::move(o)) {}

  Type type() const { return type_; }
  bool is_null() const { return type_ == Type::Null; }
  bool is_bool() const { return type_ == Type::Bool; }
  bool is_number() const { return type_ == Type::Number; }
  bool is_string() const { return type_ == Type::String; }
  bool is_array() const { return type_ == Type::Array; }
  bool is_object() const { return type_ == Type::Object; }

  bool as_bool(bool def = false) const { return is_bool() ? b_ : def; }
  double as_num(double def = 0) const { return is_number() ? n_ : def; }
  const std::string& as_str() const;
  // Mutable string access; converts the value to an empty string if needed.
  std::string& str_mut();

  const Array& items() const;
  Array& items_mut();  // converts to an empty array if needed
  const Object& members() const;

  const Value* find(std::string_view key) const;
  Value* find(std::string_view key);
  // Returns a null value when the key is missing or this is not an object.
  const Value& operator[](std::string_view key) const;
  const Value& at(size_t i) const;

  // Replace or append a member; converts to an object if needed.
  Value& set(std::string_view key, Value v);
  void push(Value v);
  size_t size() const;

  std::string dump() const;
  void dump_to(std::string& out) const;

 private:
  Type type_ = Type::Null;
  bool b_ = false;
  double n_ = 0;
  std::string s_;
  Array arr_;
  Object obj_;
};

Value parse(std::string_view text);  // throws ParseError
bool try_parse(std::string_view text, Value& out, std::string* err = nullptr);

// Appends `s` as a JSON string literal, replacing invalid UTF-8 with U+FFFD
// so arbitrary tool output (binary, Latin-1, ...) never breaks a request.
void escape_to(std::string& out, std::string_view s);

}  // namespace ax::json
