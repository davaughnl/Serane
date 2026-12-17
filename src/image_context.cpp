#include "image_context.hpp"
#include "digest.hpp"
#include <algorithm>
#include <set>

namespace ax {
using namespace json;
namespace {
// Copy only the retained parts, never the discarded base64 strings.
Value replace_content(const Value& source, Array content) {
  Object fields;
  for (const auto& [key, value] : source.members()) {
    if (key == "content") fields.emplace_back(key, Value(std::move(content)));
    else fields.emplace_back(key, value);
  }
  return Value(std::move(fields));
}
}

ImageContext::ImageContext(const Array& history, size_t count) : history_(history) {
  size_t remaining = 2, bytes = 10000000;  // combined base64 bytes, matching one full-size MCP image
  std::set<std::string> seen;
  for (size_t i = std::min(count, history.size()); i-- > 0;) {
    const Value& msg = history[i];
    if (msg["role"].as_str() != "user") continue;
    std::set<const Value*> omit;
    const auto& blocks = msg["content"].items();
    for (auto b = blocks.rbegin(); b != blocks.rend(); ++b) {
      if ((*b)["type"].as_str() != "tool_result") continue;
      const auto& parts = (*b)["content"].items();
      for (auto p = parts.rbegin(); p != parts.rend(); ++p) {
        if ((*p)["type"].as_str() != "image") continue;
        const auto& data = (*p)["source"]["data"].as_str();
        const auto& url = (*p)["source"]["url"].as_str();
        if (remaining && data.size() <= bytes && seen.insert(sha256(data.empty() ? url : data)).second) {
          --remaining;
          bytes -= data.size();
        } else omit.insert(&*p);
      }
    }
    if (omit.empty()) continue;
    Array projected;
    for (const Value& block : blocks) {
      if (block["type"].as_str() != "tool_result" || !block["content"].is_array()) {
        projected.push_back(block);
        continue;
      }
      Array parts;
      for (const Value& part : block["content"].items()) {
        if (!omit.count(&part)) parts.push_back(part);
        else parts.emplace_back(Object{{"type", "text"}, {"text", "[Earlier or duplicate tool image omitted. Request a fresh observation if needed.]"}});
      }
      projected.push_back(replace_content(block, std::move(parts)));
    }
    replacements_.emplace(i, replace_content(msg, std::move(projected)));
  }
}
}
