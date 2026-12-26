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
    if (!text.empty()) text += "\n\n";  // serane's notes and instructions are separate blocks before the user's text
    text += p["text"].as_str();
  }
  return images ? Value(std::move(parts)) : Value(text);
}

void append_assistant(const Value& message, const CompletionsRequest& req, Array& out) {
  const Value& content = message["content"];
  if (content.at(0)["type"].as_str() == "compaction") {
    out.emplace_back(Object{{"role", "user"}, {"content", content.at(0)["content"]}});
    return;
  }
  std::string text, reasoning;
  Array calls;
  for (const Value& block : content.items()) {
    const std::string& type = block["type"].as_str();
    if (type == "text") text += block["text"].as_str();
    else if (type == "thinking") reasoning += block["thinking"].as_str();
    else if (type == "tool_use")
      calls.emplace_back(Object{{"id", block["id"]}, {"type", "function"},
          {"function", Value(Object{{"name", block["name"]}, {"arguments", block["input"].dump()}})}});
  }
  if (text.empty() && calls.empty()) return;
  Value converted(Object{{"role", "assistant"}, {"content", text.empty() ? Value() : Value(text)}});
  if (!calls.empty()) converted.set("tool_calls", Value(std::move(calls)));
  if (req.compat.reasoning_replay && message["model"].as_str() == req.model && !reasoning.empty())
    converted.set("reasoning_content", reasoning);
  out.push_back(std::move(converted));
}

// The result becomes a "tool" message. Its images can only go in a user message, so they are added to `parts`.
Value tool_message(const Value& block, const CompletionsRequest& req, Array& parts) {
  const std::string& id = block["tool_use_id"].as_str();
  std::string text = block["content"].as_str();
  for (const Value& part : block["content"].items()) {
    if (!text.empty()) text += '\n';
    if (part["type"].as_str() != "image") {
      text += part["text"].as_str();
    } else if (!req.images) {
      text += "[Image omitted: this model accepts text only. Use a text observation instead.]";
    } else {
      text += "[image: in the message after the results]";
      parts.push_back(text_part("Image returned by tool call " + id + ":"));
      parts.push_back(image_part(part, req.images));
    }
  }
  if (block["is_error"].as_bool()) text = "[failed]\n" + text;
  return Value(Object{{"role", "tool"}, {"tool_call_id", id}, {"content", text.empty() ? "(empty)" : text}});
}

void append_user(const Value& message, const CompletionsRequest& req, Array& out) {
  const Value& content = message["content"];
  Array parts;
  if (content.is_string()) parts.push_back(text_part(content.as_str()));
  for (const Value& block : content.items()) {
    const std::string& type = block["type"].as_str();
    if (type == "text") parts.push_back(text_part(block["text"].as_str()));
    else if (type == "image") parts.push_back(image_part(block, req.images));
    else if (type == "tool_result") out.push_back(tool_message(block, req, parts));
  }
  if (!parts.empty()) out.emplace_back(Object{{"role", "user"}, {"content", user_content(std::move(parts))}});
}

Array function_definitions(const Value& tools) {
  Array out;
  for (const Value& t : tools.items())
    out.emplace_back(Object{{"type", "function"},
        {"function", Value(Object{{"name", t["name"]}, {"description", t["description"]}, {"parameters", t["input_schema"]}})}});
  return out;
}

std::string aliased(std::string effort, const CompletionsOptions& compat) {
  for (const auto& [from, to] : compat.effort_aliases)
    if (effort == from) effort = to;
  return effort;
}

}  // namespace

Value completions_body(const CompletionsRequest& req, const std::string& instructions,
                       const Value& tools, const Array& history, size_t count) {
  Array messages{Value(Object{{"role", req.compat.system_role}, {"content", instructions}})};
  ImageContext context(history, req.images ? count : 0);
  for (size_t i = 0; i < std::min(count, history.size()); ++i) {
    const Value& message = context[i];
    if (message["role"].as_str() == "assistant") append_assistant(message, req, messages);
    else append_user(message, req, messages);
  }
  if (req.summarize)
    messages.emplace_back(Object{{"role", "user"}, {"content", summary_request()["content"].at(0)["text"]}});

  Value body(Object{{"model", req.model}, {"stream", true}, {"messages", Value(std::move(messages))},
                    {req.compat.max_tokens_field, req.max_tokens}});
  if (Array definitions = function_definitions(tools); !definitions.empty()) {
    body.set("tools", Value(std::move(definitions)));
    if (req.summarize) body.set("tool_choice", "none");
  }
  if (req.compat.stream_usage) body.set("stream_options", Value(Object{{"include_usage", true}}));
  if (req.reasoning && req.compat.reasoning_effort && req.effort != "default")
    body.set("reasoning_effort", aliased(req.effort, req.compat));
  return body;
}

}  // namespace ax
