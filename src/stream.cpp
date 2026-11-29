#include "stream.hpp"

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
  json::Value ev;
  if (!json::try_parse(data, ev)) return;
  const std::string& type = ev["type"].as_str();

  if (type == "message_start") {
    read_usage(ev["message"]["usage"], usage);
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
  } else if (type == "message_stop") {
    done = true;
  } else if (type == "error") {
    error_type = ev["error"]["type"].as_str();
    error_message = ev["error"]["message"].as_str();
  }
}

}  // namespace ax
