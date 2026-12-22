#include "stream.hpp"

#include <algorithm>
#include <cmath>

#include "responses.hpp"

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

void StreamAccumulator::invalid(std::string message) {
  error_type = "invalid_response";
  error_message = std::move(message);
}

void StreamAccumulator::handle(std::string_view event, std::string_view data) {
  if (done || !error_type.empty() || event == "ping" || data.empty()) return;
  if (data == "[DONE]") {
    if (api_ == Api::OpenAICompletions) finish_completions();
    return;
  }
  json::Value ev;
  if (!json::try_parse(data, ev) || !ev.is_object()) return invalid("Malformed JSON stream event");
  const std::string& type = ev["type"].as_str();
  if (api_ != Api::OpenAICompletions && type.empty()) return invalid("Missing stream event type");
  if (type.starts_with("content_block_") || ev.find("output_index")) {
    double index = ev[type.starts_with("content_block_") ? "index" : "output_index"].as_num(-1);
    if (!std::isfinite(index) || index < 0 || index > 4095 || index != std::floor(index))
      return invalid("Invalid stream block index");
  }
  if (api_ == Api::OpenAIResponses) return handle_responses(type, ev);
  if (api_ == Api::OpenAICompletions) return handle_completions(ev);

  if (type == "message_start") {
    read_usage(ev["message"]["usage"], usage);
    read_compaction_usage(ev["message"]["usage"], compaction_usage);
  } else if (type == "content_block_start") {
    size_t i = static_cast<size_t>(ev["index"].as_num());
    if (i != blocks.size() || ev["content_block"]["type"].as_str().empty()) return invalid("Invalid block start");
    open_blocks_.insert(i);
    blocks.push_back(ev["content_block"]);
    partial_json_.emplace_back();
    got_content = true;
    if (cb_.on_block_start) cb_.on_block_start(blocks[i]);
  } else if (type == "content_block_delta") {
    size_t i = static_cast<size_t>(ev["index"].as_num());
    json::Value* b = block(i);
    if (!b || !open_blocks_.count(i)) return invalid("Event outside an open block");
    const json::Value& d = ev["delta"];
    const std::string& dt = d["type"].as_str();
    const auto& kind = (*b)["type"].as_str();
    if ((kind == "tool_use" || kind == "server_tool_use") &&
        (dt != "input_json_delta" || !d["partial_json"].is_string())) return invalid("Malformed tool delta");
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
      tool_input(i, (*b)["name"].as_str(), false, d["partial_json"].as_str());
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
    if (!b || !open_blocks_.erase(i)) return invalid("Unexpected block stop");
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
    if (!open_blocks_.empty()) return invalid("Stream ended with unfinished blocks");
    std::set<std::string> ids;
    for (const auto& b : blocks) {
      if (b["type"].as_str() != "tool_use") continue;
      if (b["id"].as_str().empty() || !ids.insert(b["id"].as_str()).second ||
          b["name"].as_str().empty() || !b["input"].is_object()) return invalid("Invalid tool block");
      if (stop_reason != "tool_use" && stop_reason != "refusal" && stop_reason != "max_tokens" &&
          stop_reason != "model_context_window_exceeded") return invalid("Unexpected tool stop reason");
    }
    done = true;
  } else if (type == "error") {
    error_type = ev["error"]["type"].as_str();
    if (error_type.empty()) error_type = "api_error";
    error_message = ev["error"]["message"].as_str();
  }
}

void StreamAccumulator::tool_input(size_t index, const std::string& tool, bool raw, const std::string& text) {
  if (cb_.on_input && !text.empty()) cb_.on_input(index, tool, raw, text);
}

static const char* kind_of(const json::Value& item) {
  const std::string& t = item["type"].as_str();
  return t == "message" ? "text" : t == "reasoning" ? "thinking" : t == "function_call" || t == "custom_tool_call" ? "tool_use" : "other";
}

void StreamAccumulator::response_item(size_t i, const json::Value& item) {
  using namespace json;
  if (item["type"].as_str().empty()) return invalid("Missing output item type");
  const char* kind = kind_of(item);
  got_content = true;
  Value block(Object{{"type", kind}});
  if (started_items_.insert(i).second && cb_.on_block_start) cb_.on_block_start(block);
  if (item["type"].as_str() == "message") {
    std::string text;
    for (const auto& part : item["content"].items()) text += part["text"].as_str() + part["refusal"].as_str();
    auto& sent = emitted_[i];
    if (!text.starts_with(sent)) return invalid("Final output differs from streamed text");
    if (text.size() > sent.size() && cb_.on_delta) cb_.on_delta("text", std::string_view(text).substr(sent.size()));
    sent = std::move(text);
  }
  if (!done_items_.count(i) && cb_.on_block_stop) cb_.on_block_stop(block);
  done_items_[i] = item;
}

void StreamAccumulator::handle_responses(const std::string& type, const json::Value& ev) {
  using json::Object;
  using json::Value;
  const size_t i = static_cast<size_t>(ev["output_index"].as_num());
  if (type == "response.output_item.added" || type == "response.output_item.done" ||
      type == "response.output_text.delta" || type == "response.refusal.delta") {
    if (!ev.find("output_index") || done_items_.count(i)) return invalid("Unexpected output item event");
  }
  const auto& id = ev["item_id"].as_str().empty() ? ev["item"]["id"].as_str() : ev["item_id"].as_str();
  if (!id.empty()) {
    if (item_ids_.count(i) && item_ids_[i] != id) return invalid("Output item changed identity");
    item_ids_[i] = id;
  }
  auto start = [&](const char* kind) {
    got_content = true;
    if (started_items_.insert(i).second && cb_.on_block_start) cb_.on_block_start(Value(Object{{"type", kind}}));
  };
  auto show = [&](const char* kind, const std::string& text) {
    start(kind);
    if (text.empty()) return;
    if (std::string_view(kind) == "text") emitted_[i] += text;
    if (cb_.on_delta) cb_.on_delta(kind, text);
  };
  if (type == "response.output_item.added") {
    start(kind_of(ev["item"]));
    if (const std::string& name = ev["item"]["name"].as_str(); !name.empty()) call_names_[i] = name;
  } else if (type == "response.function_call_arguments.delta") {
    tool_input(i, call_names_[i], false, ev["delta"].as_str());
  } else if (type == "response.custom_tool_call_input.delta") {
    tool_input(i, call_names_[i], true, ev["delta"].as_str());
  } else if (type == "response.reasoning_summary_part.added") {
    // Parts are joined with blank lines, as they are in the finished block.
    if (cb_.reasoning_summaries && ev["summary_index"].as_num() > 0) show("thinking", "\n\n");
  } else if (type == "response.reasoning_summary_text.delta") {
    if (cb_.reasoning_summaries) show("thinking", ev["delta"].as_str());
  } else if (type == "response.output_text.delta" || type == "response.refusal.delta") {
    show("text", ev["delta"].as_str());
  } else if (type == "response.reasoning_text.delta") {
    show("thinking", ev["delta"].as_str());
  } else if (type == "response.output_item.done") {
    response_item(i, ev["item"]);
  } else if (type == "response.completed" || type == "response.incomplete") {
    if (!ev["response"].is_object() || (ev["response"].find("output") && !ev["response"]["output"].is_array()))
      return invalid("Malformed final response");
    finish_responses(ev["response"]);
    if (!error_type.empty()) return;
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
    usage.reasoning = num(u["output_tokens_details"]["reasoning_tokens"]);
  }

  if (!error_type.empty()) return;
  size_t index = 0;
  std::map<std::string, size_t> slots;
  for (const auto& [slot, id] : item_ids_)
    if (!slots.emplace(id, slot).second) return invalid("Duplicate output item identity");
  std::set<size_t> used_slots;
  std::set<std::string> final_ids;
  for (const auto& item : response["output"].items()) {
    size_t target = index++;
    const auto& id = item["id"].as_str();
    if (!id.empty()) {
      if (!final_ids.insert(id).second) return invalid("Duplicate response item");
      if (auto slot = slots.find(id); slot != slots.end()) target = slot->second;
      if (item_ids_.count(target) && item_ids_[target] != id) return invalid("Conflicting response items");
    }
    if (!used_slots.insert(target).second) return invalid("Ambiguous output slot");
    if (auto old = done_items_.find(target); old != done_items_.end()) {
      if (old->second["type"].as_str() != item["type"].as_str()) return invalid("Conflicting item types");
      if (item["type"].as_str() == "function_call" || item["type"].as_str() == "custom_tool_call") {
        for (const char* key : {"name", "call_id", "arguments", "input"})
          if (old->second[key].as_str() != item[key].as_str()) return invalid("Conflicting function call");
      }
    }
    response_item(target, item);
    if (!error_type.empty()) return;
  }
  for (size_t slot : started_items_)
    if (!done_items_.count(slot)) return invalid("Unfinished response item");
  std::set<std::string> ids;
  items.clear();
  for (auto& [i, item] : done_items_) items.push_back(item);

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
      const auto& id = item["call_id"].as_str();
      if (id.empty() || !ids.insert(id).second || item["name"].as_str().empty() ||
          !item["arguments"].is_string()) return invalid("Invalid function call");
      if (item.find("status") && item["status"].as_str() != "completed")
        input_errors[blocks.size()] = "function call was not completed";
      const std::string& args = item["arguments"].as_str();
      Value input(Object{});
      std::string err;
      if (args.empty() || !json::try_parse(args, input, &err) || !input.is_object()) {
        input_errors[blocks.size()] = (err.empty() ? "input is not a JSON object" : err) + " | raw: " + args.substr(0, 300);
        input = Value(Object{});
        item.set("arguments", "{}");  // it has to be valid to be sent back
      }
      blocks.push_back(Value(Object{{"type", "tool_use"}, {"id", item["call_id"]}, {"name", item["name"]}, {"input", std::move(input)}}));
    } else if (type == "custom_tool_call") {
      // A freeform tool's raw text: in history it is the input's one parameter (see freeform_parameter).
      calls = true;
      const auto& id = item["call_id"].as_str();
      if (id.empty() || !ids.insert(id).second || item["name"].as_str().empty() || !item["input"].is_string())
        return invalid("Invalid custom tool call");
      if (item.find("status") && item["status"].as_str() != "completed")
        input_errors[blocks.size()] = "custom tool call was not completed";
      const std::string parameter(freeform_parameter(item["name"].as_str()));
      Value input(Object{});
      if (parameter.empty()) input_errors[blocks.size()] = "this tool takes JSON input, not raw text";
      else input.set(parameter, item["input"]);
      blocks.push_back(Value(Object{{"type", "tool_use"}, {"id", item["call_id"]}, {"name", item["name"]}, {"input", std::move(input)}}));
    }
  }
  stop_reason = refused ? "refusal" : calls ? "tool_use" : "end_turn";
}

}  // namespace ax
