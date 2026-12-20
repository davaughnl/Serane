#include "completions.hpp"
#include "image_context.hpp"

#include <algorithm>
#include <stdexcept>

#include "responses.hpp"

namespace ax {
namespace {

using json::Array;
using json::Object;
using json::Value;

Value text_part(const std::string& text) { return Value(Object{{"type", "text"}, {"text", text}}); }

Value image_part(const Value& block, bool supported) {
  if (!supported) throw std::invalid_argument("the selected model has no image input; choose a vision model or set models.json images: true");
  const Value& source = block["source"];
  const std::string url = source["type"].as_str() == "url" ? source["url"].as_str()
      : "data:" + source["media_type"].as_str() + ";base64," + source["data"].as_str();
  return Value(Object{{"type", "image_url"}, {"image_url", Value(Object{{"url", url}})}});
}

Value user_content(Array parts) {
  bool images = false;
  std::string text;
  for (const auto& p : parts) {
    images = images || p["type"].as_str() != "text";
    if (!text.empty()) text += "\n\n";  // pikachu's notes and instructions are separate blocks before the user's text
    text += p["text"].as_str();
  }
  return images ? Value(std::move(parts)) : Value(text);
}

void append_message(const Value& message, const CompletionsRequest& req, Array& out) {
  const Value& content = message["content"];
  if (message["role"].as_str() == "assistant") {
    if (content.at(0)["type"].as_str() == "compaction") {
      out.push_back(Value(Object{{"role", "user"}, {"content", content.at(0)["content"]}}));
      return;
    }
    std::string text, reasoning;
    Array calls;
    for (const Value& block : content.items()) {
      const std::string& type = block["type"].as_str();
      if (type == "text") text += block["text"].as_str();
      else if (type == "thinking") reasoning += block["thinking"].as_str();
      else if (type == "tool_use") {
        calls.push_back(Value(Object{{"id", block["id"]}, {"type", "function"},
            {"function", Value(Object{{"name", block["name"]}, {"arguments", block["input"].dump()}})}}));
      }
    }
    if (text.empty() && calls.empty()) return;
    Value converted(Object{{"role", "assistant"}, {"content", text.empty() ? Value() : Value(text)}});
    if (!calls.empty()) converted.set("tool_calls", Value(std::move(calls)));
    if (req.compat.reasoning_replay && message["model"].as_str() == req.model && !reasoning.empty())
      converted.set("reasoning_content", reasoning);
    out.push_back(std::move(converted));
    return;
  }

  Array parts;
  if (content.is_string()) parts.push_back(text_part(content.as_str()));
  for (const Value& block : content.items()) {
    const std::string& type = block["type"].as_str();
    if (type == "text") parts.push_back(text_part(block["text"].as_str()));
    else if (type == "image") parts.push_back(image_part(block, req.images));
    else if (type == "tool_result") {
      const std::string& id = block["tool_use_id"].as_str();
      std::string text = block["content"].as_str();
      for (const Value& part : block["content"].items()) {
        if (!text.empty()) text += '\n';
        if (part["type"].as_str() == "image") {
          if (!req.images) {
            text += "[Image omitted: this model accepts text only. Use a text observation instead.]";
            continue;
          }
          text += "[image: in the message after the results]";
          parts.push_back(text_part("Image returned by tool call " + id + ":"));
          parts.push_back(image_part(part, req.images));
        } else text += part["text"].as_str();
      }
      if (block["is_error"].as_bool()) text = "[failed]\n" + text;
      out.push_back(Value(Object{{"role", "tool"}, {"tool_call_id", id}, {"content", text.empty() ? "(empty)" : text}}));
    }
  }
  if (!parts.empty()) out.push_back(Value(Object{{"role", "user"}, {"content", user_content(std::move(parts))}}));
}

}  // namespace

Value completions_body(const CompletionsRequest& req, const std::string& instructions,
                       const Value& tools, const Array& history, size_t count) {
  Array messages{Value(Object{{"role", req.compat.system_role}, {"content", instructions}})};
  ImageContext context(history, req.images ? count : 0);
  for (size_t i = 0; i < std::min(count, history.size()); ++i) append_message(context[i], req, messages);
  if (req.summarize) {
    const Value summary = summary_request();
    messages.push_back(Value(Object{{"role", "user"}, {"content", summary["content"].at(0)["text"]}}));
  }
  Array definitions;
  for (const auto& t : tools.items())
    definitions.push_back(Value(Object{{"type", "function"},
        {"function", Value(Object{{"name", t["name"]}, {"description", t["description"]}, {"parameters", t["input_schema"]}})}}));
  Value body(Object{{"model", req.model}, {"stream", true}, {"messages", Value(std::move(messages))},
                    {req.compat.max_tokens_field, req.max_tokens}});
  if (!definitions.empty()) {
    body.set("tools", Value(std::move(definitions)));
    if (req.summarize) body.set("tool_choice", "none");
  }
  if (req.compat.stream_usage) body.set("stream_options", Value(Object{{"include_usage", true}}));
  if (req.reasoning && req.compat.reasoning_effort && req.effort != "default") {
    std::string effort = req.effort;
    for (const auto& [from, to] : req.compat.effort_aliases)
      if (effort == from) effort = to;
    body.set("reasoning_effort", effort);
  }
  return body;
}

}  // namespace ax
