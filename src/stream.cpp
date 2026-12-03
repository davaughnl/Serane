#include "stream.hpp"

#include <algorithm>

namespace ax {

namespace {

void read_usage(const json::Value& u, Usage& out) {
  if (!u.is_object()) return;
  if (auto* v = u.find("input_tokens")) out.input = static_cast<int64_t>(v->as_num());
  if (auto* v = u.find("output_tokens")) out.output = static_cast<int64_t>(v->as_num());
  if (auto* v = u.find("cache_read_input_tokens")) out.cache_read = static_cast<int64_t>(v->as_num());
  if (auto* v = u.find("cache_creation_input_tokens"))
    out.cache_write = static_cast<int64_t>(v->as_num());
}

void read_compaction_usage(const json::Value& u, Usage& out) {
  const json::Value* list = u.find("iterations");
  if (!list || !list->is_array()) return;
  out = Usage{};
  for (const json::Value& it : list->items()) {
    if (it["type"].as_str() != "compaction") continue;
    Usage one;
    read_usage(it, one);
    out += one;
  }
}

void append_field(json::Value& obj, std::string_view key, std::string_view text) {
  json::Value* f = obj.find(key);
  if (!f) f = &obj.set(key, json::Value(std::string()));
  f->str_mut().append(text);
}

}  // namespace

json::Value* StreamAccumulator::block(size_t i) {
  return i < blocks.size() ? &blocks[i] : nullptr;
}

void StreamAccumulator::handle(std::string_view event, std::string_view data) {
  if (event == "ping" || data.empty()) return;
  if (api_ == Api::OpenAICompletions && data == "[DONE]") return finish_completions();
  json::Value ev;
  if (!json::try_parse(data, ev)) {
    if (api_ == Api::OpenAICompletions) {
      error_type = "invalid_response";
      error_message = "Chat Completions sent malformed JSON";
    }
    return;
  }
  const std::string& type = ev["type"].as_str();
  if (api_ == Api::OpenAIResponses) return handle_responses(type, ev);
  if (api_ == Api::OpenAICompletions) return handle_completions(ev);

  if (type == "message_start") {
    read_usage(ev["message"]["usage"], usage);
    read_compaction_usage(ev["message"]["usage"], compaction_usage);
  } else if (type == "content_block_start") {
    size_t i = static_cast<size_t>(ev["index"].as_num());
    if (blocks.size() <= i) {
      blocks.resize(i + 1);
      partial_json_.resize(i + 1);
    }
    blocks[i] = ev["content_block"];
    got_content = true;
    if (cb_.on_block_start) cb_.on_block_start(blocks[i]);
  } else if (type == "content_block_delta") {
    size_t i = static_cast<size_t>(ev["index"].as_num());
    json::Value* b = block(i);
    if (!b) return;
    const json::Value& d = ev["delta"];
    const std::string& dt = d["type"].as_str();
    if (dt == "text_delta") {
      const std::string& t = d["text"].as_str();
      append_field(*b, "text", t);
      if (cb_.on_delta) cb_.on_delta("text", t);
    } else if (dt == "thinking_delta") {
      const std::string& t = d["thinking"].as_str();
      append_field(*b, "thinking", t);
      if (cb_.on_delta) cb_.on_delta("thinking", t);
    } else if (dt == "signature_delta") {
      append_field(*b, "signature", d["signature"].as_str());
    } else if (dt == "input_json_delta") {
      partial_json_[i] += d["partial_json"].as_str();
    } else if (dt == "compaction_delta") {
      if (const json::Value* c = d.find("content"); c && c->is_string()) append_field(*b, "content", c->as_str());
    } else if (dt == "citations_delta") {
      json::Value* c = b->find("citations");
      if (!c || !c->is_array()) c = &b->set("citations", json::Value(json::Array{}));
      c->push(d["citation"]);
    }
  } else if (type == "content_block_stop") {
    size_t i = static_cast<size_t>(ev["index"].as_num());
    json::Value* b = block(i);
    if (!b) return;
    const std::string& bt = (*b)["type"].as_str();
    if ((bt == "tool_use" || bt == "server_tool_use") && !partial_json_[i].empty()) {
      // Strict parse: a truncated or malformed input must not run.
      json::Value input;
      std::string err;
      if (json::try_parse(partial_json_[i], input, &err) && input.is_object()) {
        b->set("input", std::move(input));
      } else {
        input_errors[i] = (err.empty() ? "input is not a JSON object" : err) +
                          " | raw: " + partial_json_[i].substr(0, 300);
        b->set("input", json::Value(json::Object{}));
      }
    }
    if (cb_.on_block_stop) cb_.on_block_stop(*b);
  } else if (type == "message_delta") {
    if (auto* sr = ev["delta"].find("stop_reason"); sr && sr->is_string()) stop_reason = sr->as_str();
    // message_delta usage is cumulative; only overwrite what it carries.
    read_usage(ev["usage"], usage);
    read_compaction_usage(ev["usage"], compaction_usage);
  } else if (type == "message_stop") {
    done = true;
  } else if (type == "error") {
    error_type = ev["error"]["type"].as_str();
    error_message = ev["error"]["message"].as_str();
  }
}

void StreamAccumulator::handle_responses(const std::string& type, const json::Value& ev) {
  using json::Object;
  using json::Value;
  const size_t i = static_cast<size_t>(ev["output_index"].as_num());
  auto start = [&](const char* kind) {
    got_content = true;
    if (shown_.emplace(i, false).second && cb_.on_block_start) cb_.on_block_start(Value(Object{{"type", kind}}));
  };
  auto show = [&](const char* kind, const std::string& text) {
    start(kind);
    if (text.empty()) return;
    shown_[i] = true;
    if (cb_.on_delta) cb_.on_delta(kind, text);
  };
  auto kind_of = [](const Value& item) {
    const std::string& t = item["type"].as_str();
    return t == "message" ? "text" : t == "reasoning" ? "thinking" : t == "function_call" ? "tool_use" : "other";
  };

  if (type == "response.output_item.added") {
    start(kind_of(ev["item"]));
  } else if (type == "response.output_text.delta" || type == "response.refusal.delta") {
    show("text", ev["delta"].as_str());
  } else if (type == "response.reasoning_summary_text.delta" || type == "response.reasoning_text.delta") {
    show("thinking", ev["delta"].as_str());
  } else if (type == "response.reasoning_summary_part.added") {
    if (auto it = shown_.find(i); it != shown_.end() && it->second) show("thinking", "\n\n");
  } else if (type == "response.output_item.done") {
    const Value& item = ev["item"];
    const char* kind = kind_of(item);
    start(kind);
    if (item["type"].as_str() == "message" && !shown_[i])  // it came all at once
      for (const Value& c : item["content"].items()) show("text", c["text"].as_str() + c["refusal"].as_str());
    done_items_[i] = item;
    if (cb_.on_block_stop) cb_.on_block_stop(Value(Object{{"type", kind}}));
  } else if (type == "response.completed" || type == "response.incomplete") {
    finish_responses(ev["response"]);
    const std::string& reason = ev["response"]["incomplete_details"]["reason"].as_str();
    if (type == "response.incomplete")
      stop_reason = reason == "max_output_tokens" ? "max_tokens" : reason == "content_filter" ? "refusal" : "incomplete";
    done = true;
  } else if (type == "response.failed" || type == "error") {
    const Value& nested = type == "error" ? ev["error"] : ev["response"]["error"];
    const Value& e = nested.is_object() ? nested : ev;
    error_type = e["code"].as_str();
    if (error_type.empty() && e["type"].as_str() != "error") error_type = e["type"].as_str();
    if (error_type.empty()) error_type = "error";
    error_message = e["message"].as_str();
    if (type == "response.failed") finish_responses(ev["response"]);  // for its usage
  }
}

void StreamAccumulator::finish_responses(const json::Value& response) {
  using json::Object;
  using json::Value;
  const Value& u = response["usage"];
  if (u.is_object()) {
    // Unlike in the Messages API, cached tokens are part of input_tokens.
    auto num = [](const Value& v) { return static_cast<int64_t>(v.as_num()); };
    usage.cache_read = num(u["input_tokens_details"]["cached_tokens"]);
    usage.cache_write = num(u["input_tokens_details"]["cache_write_tokens"]);
    usage.input = std::max<int64_t>(0, num(u["input_tokens"]) - usage.cache_read - usage.cache_write);
    usage.output = num(u["output_tokens"]);
  }

  items.clear();
  for (auto& [i, item] : done_items_) items.push_back(item);
  if (items.empty()) items = response["output"].items();
  blocks.clear();
  input_errors.clear();
  bool calls = false, refused = false;
  for (Value& item : items) {
    const std::string type = item["type"].as_str();
    if (type == "message") {
      std::string text;
      for (const Value& c : item["content"].items()) {
        text += c["text"].as_str() + c["refusal"].as_str();
        refused = refused || c["type"].as_str() == "refusal";
      }
      blocks.push_back(Value(Object{{"type", "text"}, {"text", text}}));
    } else if (type == "reasoning") {
      std::string text;
      for (const Value& s : item["summary"].items()) text += (text.empty() ? "" : "\n\n") + s["text"].as_str();
      blocks.push_back(Value(Object{{"type", "thinking"}, {"thinking", text}}));
    } else if (type == "function_call") {
      calls = true;
      const std::string& args = item["arguments"].as_str();
      Value input(Object{});
      std::string err;
      if (args.empty() || !json::try_parse(args, input, &err) || !input.is_object()) {
        // A tool without parameters may come without arguments.
        if (!args.empty()) input_errors[blocks.size()] = (err.empty() ? "input is not a JSON object" : err) + " | raw: " + args.substr(0, 300);
        input = Value(Object{});
        item.set("arguments", "{}");  // it has to be valid to be sent back
      }
      blocks.push_back(Value(Object{{"type", "tool_use"}, {"id", item["call_id"]}, {"name", item["name"]}, {"input", std::move(input)}}));
    }
  }
  stop_reason = refused ? "refusal" : calls ? "tool_use" : "end_turn";
}

}  // namespace ax
