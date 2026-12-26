#include "image_context.hpp"

#include <algorithm>
#include <ranges>
#include <set>

#include "digest.hpp"

namespace ax {
namespace {
using namespace json;

// Copies only what is kept, never the base64 strings being replaced.
Value with_content(const Value& source, Array content) {
  Object fields;
  for (const auto& [key, value] : source.members())
    fields.emplace_back(key, key == "content" ? Value(std::move(content)) : value);
  return Value(std::move(fields));
}
}  // namespace

ImageContext::ImageContext(const Array& history, size_t count) : history_(history) {
  size_t slots = 2, bytes = 10000000;  // base64 bytes in total: one full-size MCP image
  std::set<std::string> seen;
  for (size_t i = std::min(count, history.size()); i-- > 0;) {
    const Value& message = history[i];
    if (message["role"].as_str() != "user") continue;
    std::set<const Value*> omit;
    const Array& blocks = message["content"].items();
    for (const Value& block : blocks | std::views::reverse) {
      if (block["type"].as_str() != "tool_result") continue;
      for (const Value& part : block["content"].items() | std::views::reverse) {
        if (part["type"].as_str() != "image") continue;
        const std::string& data = part["source"]["data"].as_str();
        const std::string& id = data.empty() ? part["source"]["url"].as_str() : data;
        if (slots && data.size() <= bytes && seen.insert(sha256(id)).second) --slots, bytes -= data.size();
        else omit.insert(&part);
      }
    }
    if (omit.empty()) continue;
    Array kept;
    for (const Value& block : blocks) {
      if (block["type"].as_str() != "tool_result" || !block["content"].is_array()) {
        kept.push_back(block);
        continue;
      }
      Array parts;
      for (const Value& part : block["content"].items()) {
        if (!omit.contains(&part)) parts.push_back(part);
        else parts.emplace_back(Object{{"type", "text"},
                                       {"text", "[Earlier or duplicate tool image omitted. Request a fresh observation if needed.]"}});
      }
      kept.push_back(with_content(block, std::move(parts)));
    }
    replacements_.emplace(i, with_content(message, std::move(kept)));
  }
}
}  // namespace ax
