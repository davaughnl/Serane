#pragma once
#include <map>
#include "json.hpp"

namespace ax {
// The history as one request sends it, with only the newest tool images. The history itself isn't changed.
class ImageContext {
 public:
  ImageContext(const json::Array& history, size_t count);  // considers the first `count` messages
  const json::Value& operator[](size_t i) const {
    const auto it = replacements_.find(i);
    return it == replacements_.end() ? history_[i] : it->second;
  }
 private:
  const json::Array& history_;
  std::map<size_t, json::Value> replacements_;
};
}  // namespace ax
