#include "image_context.hpp"

#include <algorithm>
#include <ranges>
#include <set>

#include "digest.hpp"

namespace ax {
namespace {
using namespace json;

constexpr const char* kOmitted = "[Earlier or duplicate tool image omitted. Request a fresh observation if needed.]";

using Omitted = std::set<const Value*>;

// What may still be sent: the newest images, each once, while they fit.
class Budget {
 public:
  bool take(const Value& image) {
    const std::string& data = image["source"]["data"].as_str();
    const std::string& id = data.empty() ? image["source"]["url"].as_str() : data;
    if (!slots_ || data.size() > bytes_ || !seen_.insert(sha256(id)).second) return false;
    --slots_;
    bytes_ -= data.size();
    return true;
  }

 private:
  size_t slots_ = 2, bytes_ = 10000000;  // base64 bytes in total: one full-size MCP image
  std::set<std::string> seen_;
};

// The tool images of a message that don't fit, looking from its end.
Omitted over_budget(const Value& message, Budget& budget) {
  Omitted omit;
  for (const Value& block : message["content"].items() | std::views::reverse) {
    if (block["type"].as_str() != "tool_result") continue;
    for (const Value& part : block["content"].items() | std::views::reverse)
      if (part["type"].as_str() == "image" && !budget.take(part)) omit.insert(&part);
  }
  return omit;
}

// Copies only what is kept, never the base64 strings being replaced.
Value with_content(const Value& source, Array content) {
  Object fields;
  for (const auto& [key, value] : source.members())
    fields.emplace_back(key, key == "content" ? Value(std::move(content)) : value);
  return Value(std::move(fields));
}

// A tool result with a note in place of each omitted image; any other block as it is.
Value without(const Value& block, const Omitted& omit) {
  if (block["type"].as_str() != "tool_result" || !block["content"].is_array()) return block;
  Array parts;
  for (const Value& part : block["content"].items()) {
    if (omit.contains(&part)) parts.emplace_back(Object{{"type", "text"}, {"text", kOmitted}});
    else parts.push_back(part);
  }
  return with_content(block, std::move(parts));
}

}  // namespace

ImageContext::ImageContext(const Array& history, size_t count) : history_(history) {
  Budget budget;
  for (size_t i = std::min(count, history.size()); i-- > 0;) {
    const Value& message = history[i];
    if (message["role"].as_str() != "user") continue;
    const Omitted omit = over_budget(message, budget);
    if (omit.empty()) continue;
    Array blocks;
    for (const Value& block : message["content"].items()) blocks.push_back(without(block, omit));
    replacements_.emplace(i, with_content(message, std::move(blocks)));
  }
}

}  // namespace ax
