#pragma once
#include <map>
#include "json.hpp"

namespace ax {
// A request-local view. Session records and user attachments remain untouched.
class ImageContext {
 public:
  ImageContext(const json::Array& history, size_t count);
  const json::Value& operator[](size_t i) const {
    auto it = replacements_.find(i);
    return it == replacements_.end() ? history_[i] : it->second;
  }
 private:
  const json::Array& history_;
  std::map<size_t, json::Value> replacements_;
};
}
