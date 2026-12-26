#include "stream.hpp"

#include <algorithm>
#include <cmath>

#include "responses.hpp"

namespace ax {

namespace {

constexpr std::pair<std::string_view, int64_t Usage::*> kUsageCounts[] = {
    {"input_tokens", &Usage::input},
    {"output_tokens", &Usage::output},
    {"cache_read_input_tokens", &Usage::cache_read},
    {"cache_creation_input_tokens", &Usage::cache_write}};

// Takes the counts that `u` carries; the others stay as they were.
void read_usage(const json::Value& u, Usage& out) {
  if (!u.is_object()) return;
  for (const auto& [key, member] : kUsageCounts)
    if (const json::Value* count = u.find(key)) out.*member = static_cast<int64_t>(count->as_num());
}

void read_compaction_usage(const json::Value& u, Usage& out) {
  const json::Value* list = u.find("iterations");
  if (!list || !list->is_array()) return;
  Usage sum;
  for (const json::Value& iteration : list->items()) {
    if (iteration["type"].as_str() != "compaction") continue;
    Usage one;
    read_usage(iteration, one);
    sum += one;
  }
  out = sum;
}

void append_field(json::Value& obj, std::string_view key, std::string_view text) {
  json::Value* field = obj.find(key);
  if (!field) field = &obj.set(key, json::Value(std::string()));
  field->str_mut().append(text);
}

// --- Messages API

bool is_tool(const json::Value& block) {
  const std::string& type = block["type"].as_str();
  return type == "tool_use" || type == "server_tool_use";
}

size_t index_of(const json::Value& event) { return static_cast<size_t>(event["index"].as_num()); }

// Block positions that a sane reply can have.
bool usable_index(double index) {
  return std::isfinite(index) && index >= 0 && index <= 4095 && index == std::floor(index);
}

void add_citation(json::Value& block, const json::Value& citation) {
  json::Value* list = block.find("citations");
  if (!list || !list->is_array()) list = &block.set("citations", json::Value(json::Array{}));
  list->push(citation);
}

// Text that is shown as it arrives.
void show_delta(json::Value& block, const char* field, const json::Value& delta, const StreamCallbacks& cb) {
  const std::string& text = delta[field].as_str();
  append_field(block, field, text);
  if (cb.on_delta) cb.on_delta(field, text);
}

// A delta that only adds to the block, shown or not. Tool input is collected by the caller.
void apply_delta(json::Value& block, const std::string& type, const json::Value& delta, const StreamCallbacks& cb) {
  if (type == "text_delta") return show_delta(block, "text", delta, cb);
  if (type == "thinking_delta") return show_delta(block, "thinking", delta, cb);
  if (type == "citations_delta") return add_citation(block, delta["citation"]);
  if (type == "signature_delta") return append_field(block, "signature", delta["signature"].as_str());
  if (type != "compaction_delta") return;
  if (const json::Value* c = delta.find("content"); c && c->is_string()) append_field(block, "content", c->as_str());
}

// Why the text streamed for a tool's input can't be used, `err` being what the parser said.
std::string input_problem(const std::string& err, const std::string& streamed) {
  return (err.empty() ? "input is not a JSON object" : err) + " | raw: " + streamed.substr(0, 300);
}

// Sets a tool block's input from the JSON that was streamed. Strict: a truncated or malformed input must not run.
// Returns what is wrong with it, or "".
std::string set_tool_input(json::Value& block, const std::string& streamed) {
  json::Value input;
  std::string err;
  const bool usable = json::try_parse(streamed, input, &err) && input.is_object();
  block.set("input", usable ? std::move(input) : json::Value(json::Object{}));
  return usable ? "" : input_problem(err, streamed);
}

bool may_stop_with_tools(const std::string& stop_reason) {
  static constexpr std::string_view kAllowed[] = {"tool_use", "refusal", "max_tokens", "model_context_window_exceeded"};
  return std::ranges::find(kAllowed, stop_reason) != std::end(kAllowed);
}

// What is wrong with a finished message's tool calls, or null.
const char* tool_problem(const std::vector<json::Value>& blocks, const std::string& stop_reason) {
  std::set<std::string> ids;
  const bool stop_fits = may_stop_with_tools(stop_reason);
  for (const json::Value& block : blocks) {
    if (block["type"].as_str() != "tool_use") continue;
    const std::string& id = block["id"].as_str();
    const bool named = !id.empty() && !block["name"].as_str().empty();
    if (!named || !ids.insert(id).second || !block["input"].is_object()) return "Invalid tool block";
    if (!stop_fits) return "Unexpected tool stop reason";
  }
  return nullptr;
}

// --- Responses API

const char* kind_of(const json::Value& item) {
  const std::string& t = item["type"].as_str();
  if (t == "message") return "text";
  if (t == "reasoning") return "thinking";
  return t == "function_call" || t == "custom_tool_call" ? "tool_use" : "other";
}

bool is_call(const std::string& item_type) { return item_type == "function_call" || item_type == "custom_tool_call"; }

// Whether an event is about one item that isn't finished yet.
bool is_item_event(const std::string& type) {
  return type == "response.output_item.added" || type == "response.output_item.done" ||
         type == "response.output_text.delta" || type == "response.refusal.delta";
}

void read_responses_usage(const json::Value& u, Usage& usage) {
  if (!u.is_object()) return;
  // Unlike in the Messages API, cached tokens are part of input_tokens.
  auto num = [](const json::Value& v) { return static_cast<int64_t>(v.as_num()); };
  usage.cache_read = num(u["input_tokens_details"]["cached_tokens"]);
  usage.cache_write = num(u["input_tokens_details"]["cache_write_tokens"]);
  usage.input = std::max<int64_t>(0, num(u["input_tokens"]) - usage.cache_read - usage.cache_write);
  usage.output = num(u["output_tokens"]);
  usage.reasoning = num(u["output_tokens_details"]["reasoning_tokens"]);
}

// The code and message of a failure, wherever the event carries them.
void read_failure(const std::string& type, const json::Value& ev, std::string& code, std::string& message) {
  const json::Value& nested = type == "error" ? ev["error"] : ev["response"]["error"];
  const json::Value& e = nested.is_object() ? nested : ev;
  code = e["code"].as_str();
  if (code.empty() && e["type"].as_str() != "error") code = e["type"].as_str();
  if (code.empty()) code = "error";
  message = e["message"].as_str();
}

std::string incomplete_reason(const std::string& reason) {
  if (reason == "max_output_tokens") return "max_tokens";
  return reason == "content_filter" ? "refusal" : "incomplete";
}

// Why the final form of an item contradicts the one that finished earlier, or null.
const char* contradiction(const json::Value& earlier, const json::Value& item) {
  if (earlier["type"].as_str() != item["type"].as_str()) return "Conflicting item types";
  if (!is_call(item["type"].as_str())) return nullptr;
  for (const char* key : {"name", "call_id", "arguments", "input"})
    if (earlier[key].as_str() != item[key].as_str()) return "Conflicting function call";
  return nullptr;
}

json::Value text_block(const json::Value& item, bool& refused) {
  std::string text;
  for (const json::Value& c : item["content"].items()) {
    text += c["text"].as_str() + c["refusal"].as_str();
    refused = refused || c["type"].as_str() == "refusal";
  }
  return json::Value(json::Object{{"type", "text"}, {"text", text}});
}

json::Value thinking_block(const json::Value& item) {
  std::string text;
  for (const json::Value& s : item["summary"].items()) text += (text.empty() ? "" : "\n\n") + s["text"].as_str();
  return json::Value(json::Object{{"type", "thinking"}, {"thinking", text}});
}

// A call's input as the tools take it. `problem` says why it can't run, if it can't.
json::Value call_input(json::Value& item, std::string& problem) {
  json::Value input(json::Object{});
  if (item["type"].as_str() == "custom_tool_call") {
    // A freeform tool's raw text: in history it is the input's one parameter (see freeform_parameter).
    const std::string parameter(freeform_parameter(item["name"].as_str()));
    if (parameter.empty()) problem = "this tool takes JSON input, not raw text";
    else input.set(parameter, item["input"]);
    return input;
  }
  const std::string& args = item["arguments"].as_str();
  std::string err;
  if (!args.empty() && json::try_parse(args, input, &err) && input.is_object()) return input;
  problem = input_problem(err, args);
  item.set("arguments", "{}");  // it has to be valid to be sent back
  return json::Value(json::Object{});
}

json::Value tool_use_block(json::Value& item, std::string& problem) {
  json::Value input = call_input(item, problem);
  return json::Value(json::Object{
      {"type", "tool_use"}, {"id", item["call_id"]}, {"name", item["name"]}, {"input", std::move(input)}});
}

// What is wrong with a function or custom tool call, given the ids of those before it. Null if it can be taken.
const char* call_defect(const json::Value& item, std::set<std::string>& call_ids) {
  const bool custom = item["type"].as_str() == "custom_tool_call";
  const std::string& id = item["call_id"].as_str();
  if (!id.empty() && call_ids.insert(id).second && !item["name"].as_str().empty() &&
      item[custom ? "input" : "arguments"].is_string())
    return nullptr;
  return custom ? "Invalid custom tool call" : "Invalid function call";
}

// Decides where each item of the final output goes: where it was streamed, if it was.
class Placement {
 public:
  explicit Placement(const std::map<size_t, std::string>& streamed) : streamed_(streamed) {}

  // Null, or why the streamed ids can't be told apart.
  const char* index_ids() {
    for (const auto& [slot, id] : streamed_)
      if (!slots_.emplace(id, slot).second) return "Duplicate output item identity";
    return nullptr;
  }

  // Sets `slot` for the next item. Null, or why it has no place.
  const char* place(const std::string& id, size_t& slot) {
    slot = next_++;
    if (!id.empty()) {
      if (!ids_.insert(id).second) return "Duplicate response item";
      if (const auto found = slots_.find(id); found != slots_.end()) slot = found->second;
      if (const auto there = streamed_.find(slot); there != streamed_.end() && there->second != id)
        return "Conflicting response items";
    }
    return taken_.insert(slot).second ? nullptr : "Ambiguous output slot";
  }

 private:
  const std::map<size_t, std::string>& streamed_;  // the id seen at each slot
  std::map<std::string, size_t> slots_;
  std::set<std::string> ids_;
  std::set<size_t> taken_;
  size_t next_ = 0;
};

// The Messages API events that are about the message as a whole, all but message_stop.
void read_message_event(const std::string& type, const json::Value& ev, StreamAccumulator& out) {
  const auto count = [&](const json::Value& u) {
    read_usage(u, out.usage);
    read_compaction_usage(u, out.compaction_usage);
  };
  if (type == "message_start") {
    count(ev["message"]["usage"]);
  } else if (type == "message_delta") {
    if (const json::Value* sr = ev["delta"].find("stop_reason"); sr && sr->is_string()) out.stop_reason = sr->as_str();
    count(ev["usage"]);  // cumulative, so only what it carries is overwritten
  } else if (type == "error") {
    out.error_type = ev["error"]["type"].as_str();
    if (out.error_type.empty()) out.error_type = "api_error";
    out.error_message = ev["error"]["message"].as_str();
  }
}

// The blocks and stop reason of a reply, from its finished items in order. Null, or what is wrong with a call.
const char* build_blocks(StreamAccumulator& out) {
  out.blocks.clear();
  out.input_errors.clear();
  std::set<std::string> call_ids;
  bool refused = false;
  for (json::Value& item : out.items) {
    const std::string type = item["type"].as_str();
    if (type == "message") out.blocks.push_back(text_block(item, refused));
    else if (type == "reasoning") out.blocks.push_back(thinking_block(item));
    if (!is_call(type)) continue;
    if (const char* why = call_defect(item, call_ids)) return why;
    std::string problem;
    if (item.find("status") && item["status"].as_str() != "completed")
      problem = std::string(type == "custom_tool_call" ? "custom tool" : "function") + " call was not completed";
    json::Value use = tool_use_block(item, problem);
    if (!problem.empty()) out.input_errors[out.blocks.size()] = std::move(problem);
    out.blocks.push_back(std::move(use));
  }
  out.stop_reason = refused ? "refusal" : !call_ids.empty() ? "tool_use" : "end_turn";
  return nullptr;
}

}  // namespace

json::Value* StreamAccumulator::block(size_t i) { return i < blocks.size() ? &blocks[i] : nullptr; }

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
  const bool of_block = type.starts_with("content_block_");
  if ((of_block || ev.find("output_index")) && !usable_index(ev[of_block ? "index" : "output_index"].as_num(-1)))
    return invalid("Invalid stream block index");
  switch (api_) {
    case Api::OpenAIResponses: return handle_responses(type, ev);
    case Api::OpenAICompletions: return handle_completions(ev);
    default: break;
  }

  // The block an event is about, if it is still open.
  const size_t i = of_block ? index_of(ev) : 0;
  json::Value* const open = of_block && open_blocks_.count(i) ? block(i) : nullptr;
  if (type == "content_block_start") {
    if (i != blocks.size() || ev["content_block"]["type"].as_str().empty()) return invalid("Invalid block start");
    open_blocks_.insert(i);
    blocks.push_back(ev["content_block"]);
    partial_json_.emplace_back();
    got_content = true;
    if (cb_.on_block_start) cb_.on_block_start(blocks[i]);
  } else if (type == "content_block_delta") {
    if (!open) return invalid("Event outside an open block");
    const json::Value& delta = ev["delta"];
    const std::string& kind = delta["type"].as_str();
    const bool input = kind == "input_json_delta";
    if (is_tool(*open) && (!input || !delta["partial_json"].is_string())) return invalid("Malformed tool delta");
    if (!input) return apply_delta(*open, kind, delta, cb_);
    const std::string& part = delta["partial_json"].as_str();
    partial_json_[i] += part;
    tool_input(i, (*open)["name"].as_str(), false, part);
  } else if (type == "content_block_stop") {
    if (!open) return invalid("Unexpected block stop");
    open_blocks_.erase(i);
    if (is_tool(*open) && !partial_json_[i].empty()) {
      if (std::string problem = set_tool_input(*open, partial_json_[i]); !problem.empty())
        input_errors[i] = std::move(problem);
    }
    if (cb_.on_block_stop) cb_.on_block_stop(*open);
  } else if (type == "message_stop") {
    if (!open_blocks_.empty()) return invalid("Stream ended with unfinished blocks");
    if (const char* problem = tool_problem(blocks, stop_reason)) return invalid(problem);
    done = true;
  } else {
    read_message_event(type, ev, *this);
  }
}

void StreamAccumulator::tool_input(size_t index, const std::string& tool, bool raw, const std::string& text) {
  if (cb_.on_input && !text.empty()) cb_.on_input(index, tool, raw, text);
}

// An item in its final form: shows the text not yet shown, and ends it.
void StreamAccumulator::response_item(size_t i, const json::Value& item) {
  if (item["type"].as_str().empty()) return invalid("Missing output item type");
  const char* kind = kind_of(item);
  got_content = true;
  const json::Value block(json::Object{{"type", kind}});
  if (started_items_.insert(i).second && cb_.on_block_start) cb_.on_block_start(block);
  if (item["type"].as_str() == "message") {
    bool refused = false;
    std::string text = text_block(item, refused)["text"].as_str();
    std::string& sent = emitted_[i];
    if (!text.starts_with(sent)) return invalid("Final output differs from streamed text");
    if (text.size() > sent.size() && cb_.on_delta) cb_.on_delta("text", std::string_view(text).substr(sent.size()));
    sent = std::move(text);
  }
  if (!done_items_.count(i) && cb_.on_block_stop) cb_.on_block_stop(block);
  done_items_[i] = item;
}

void StreamAccumulator::handle_responses(const std::string& type, const json::Value& ev) {
  const size_t i = static_cast<size_t>(ev["output_index"].as_num());
  if (is_item_event(type) && (!ev.find("output_index") || done_items_.count(i)))
    return invalid("Unexpected output item event");
  const std::string& outer = ev["item_id"].as_str();
  if (const std::string& id = outer.empty() ? ev["item"]["id"].as_str() : outer; !id.empty()) {
    const auto [known, added] = item_ids_.try_emplace(i, id);
    if (!added && known->second != id) return invalid("Output item changed identity");
  }
  const auto start = [&](const char* kind) {
    got_content = true;
    if (started_items_.insert(i).second && cb_.on_block_start)
      cb_.on_block_start(json::Value(json::Object{{"type", kind}}));
  };
  // Passes on a piece of the item's text or reasoning, starting the item if need be.
  const auto show = [&](const char* kind, const std::string& text) {
    start(kind);
    if (text.empty()) return;
    if (std::string_view(kind) == "text") emitted_[i] += text;
    if (cb_.on_delta) cb_.on_delta(kind, text);
  };
  const std::string& delta = ev["delta"].as_str();
  if (type == "response.output_item.added") {
    start(kind_of(ev["item"]));
    if (const std::string& name = ev["item"]["name"].as_str(); !name.empty()) call_names_[i] = name;
  } else if (type == "response.output_item.done") {
    response_item(i, ev["item"]);
  } else if (type == "response.function_call_arguments.delta") {
    tool_input(i, call_names_[i], false, delta);
  } else if (type == "response.custom_tool_call_input.delta") {
    tool_input(i, call_names_[i], true, delta);
  } else if (type == "response.output_text.delta" || type == "response.refusal.delta") {
    show("text", delta);
  } else if (type == "response.reasoning_text.delta") {
    show("thinking", delta);
  } else if (type == "response.reasoning_summary_text.delta") {
    if (cb_.reasoning_summaries) show("thinking", delta);
  } else if (type == "response.reasoning_summary_part.added") {
    // Parts are joined with blank lines, as they are in the finished block.
    if (cb_.reasoning_summaries && ev["summary_index"].as_num() > 0) show("thinking", "\n\n");
  } else if (type == "response.completed" || type == "response.incomplete") {
    const json::Value& response = ev["response"];
    const json::Value* output = response.find("output");
    if (!response.is_object() || (output && !output->is_array())) return invalid("Malformed final response");
    finish_responses(response);
    if (!error_type.empty()) return;
    if (type == "response.incomplete")
      stop_reason = incomplete_reason(response["incomplete_details"]["reason"].as_str());
    done = true;
  } else if (type == "response.failed" || type == "error") {
    read_failure(type, ev, error_type, error_message);
    if (type == "response.failed") finish_responses(ev["response"]);  // for its usage
  }
}

// Matches the final output with what was streamed, then builds the reply from it.
void StreamAccumulator::finish_responses(const json::Value& response) {
  read_responses_usage(response["usage"], usage);
  if (!error_type.empty()) return;

  Placement placement(item_ids_);
  if (const char* why = placement.index_ids()) return invalid(why);
  for (const json::Value& item : response["output"].items()) {
    size_t slot = 0;
    if (const char* why = placement.place(item["id"].as_str(), slot)) return invalid(why);
    if (const auto old = done_items_.find(slot); old != done_items_.end())
      if (const char* why = contradiction(old->second, item)) return invalid(why);
    response_item(slot, item);
    if (!error_type.empty()) return;
  }
  for (const size_t slot : started_items_)
    if (!done_items_.count(slot)) return invalid("Unfinished response item");

  items.clear();
  for (const auto& [slot, item] : done_items_) items.push_back(item);
  if (const char* why = build_blocks(*this)) return invalid(why);
}

}  // namespace ax
