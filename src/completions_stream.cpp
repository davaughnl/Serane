#include "stream.hpp"

#include <algorithm>
#include <cmath>
#include <set>

namespace ax {

using json::Object;
using json::Value;

namespace {

std::string error_code(const Value& error) {
  for (const char* field : {"code", "type"})
    if (const std::string& code = error[field].as_str(); !code.empty()) return code;
  return "api_error";
}

void read_usage(const Value& u, Usage& usage) {
  auto number = [](const Value& v) {
    const double n = v.as_num();
    return std::isfinite(n) && n >= 0 && n < 1e15 ? static_cast<int64_t>(n) : int64_t{0};
  };
  const Value* hit = u.find("prompt_cache_hit_tokens");
  const int64_t prompt = number(u["prompt_tokens"]);
  usage.cache_read = std::min(number(hit ? *hit : u["prompt_tokens_details"]["cached_tokens"]), prompt);
  usage.input = prompt - usage.cache_read;
  usage.output = number(u["completion_tokens"]);
  usage.reasoning = number(u["completion_tokens_details"]["reasoning_tokens"]);
}

// The id and name of a tool call may come in pieces, or whole again with every fragment.
void extend(Value& block, const char* field, const std::string& piece) {
  if (!piece.empty() && piece != block[field].as_str()) block.set(field, block[field].as_str() + piece);
}

// Whether a piece of a tool call is shaped like one: a function, with arguments as text if any.
bool well_formed(const Value& call) {
  const Value& function = call["function"];
  return function.is_object() && (!function.find("arguments") || function["arguments"].is_string());
}

// The API numbers the calls of one reply, so that their pieces can be put together.
bool call_number(const Value& call, size_t& number) {
  const double n = call["index"].as_num(-1);
  if (!std::isfinite(n) || n < 0 || n > 4095 || std::floor(n) != n) return false;
  number = static_cast<size_t>(n);
  return true;
}

// A call's arguments as its input. If they can't be one, the input is empty and `problem` says why.
Value parse_arguments(const std::string& raw, std::string& problem) {
  Value input(Object{});
  std::string error;
  if (json::try_parse(raw, input, &error) && input.is_object()) return input;
  problem = "invalid tool arguments: " + (error.empty() ? "expected a JSON object" : error);
  return Value(Object{});
}

// Every call needs a name and an id of its own to be answered.
template <class Calls, class Blocks>
bool identified(const Calls& calls, Blocks& blocks) {
  std::set<std::string> ids;
  return std::all_of(calls.begin(), calls.end(), [&](const auto& call) {
    Value& block = blocks[call.second];
    const std::string& id = block["id"].as_str();
    return !id.empty() && !block["name"].as_str().empty() && ids.insert(id).second;
  });
}

// Fragments of parallel calls can arrive out of order, but they run in the order the API numbered them. The
// calls trade places among themselves, and their errors move with them.
template <class Calls, class Blocks>
void put_in_call_order(const Calls& calls, Blocks& blocks, std::map<size_t, std::string>& errors) {
  Blocks ordered = blocks;
  std::map<size_t, std::string> moved;
  size_t slot = 0;
  for (const auto& [number, index] : calls) {
    while (slot < blocks.size() && blocks[slot]["type"].as_str() != "tool_use") ++slot;
    ordered[slot] = blocks[index];
    if (const auto error = errors.find(index); error != errors.end()) moved[slot] = error->second;
    ++slot;
  }
  blocks = std::move(ordered);
  errors = std::move(moved);
}

std::string stop_reason_for(const std::string& finish, bool refused, bool has_calls) {
  if (refused || finish == "content_filter") return "refusal";
  if (finish == "length") return "max_tokens";
  if (finish == "tool_calls" || (finish == "stop" && has_calls)) return "tool_use";
  return finish == "stop" ? "end_turn" : "incomplete";
}

}  // namespace

size_t StreamAccumulator::completion_block(const char* kind) {
  const size_t index = blocks.size();
  if (index && blocks.back()["type"].as_str() != "tool_use" && completion_closed_.insert(index - 1).second)
    if (cb_.on_block_stop) cb_.on_block_stop(blocks.back());
  blocks.push_back(Value(Object{{"type", kind}}));
  partial_json_.resize(blocks.size());
  got_content = true;
  if (cb_.on_block_start) cb_.on_block_start(blocks.back());
  return index;
}

void StreamAccumulator::completion_text(const char* kind, const std::string& text) {
  if (text.empty()) return;
  auto found = completion_text_blocks_.find(kind);
  const size_t index = found == completion_text_blocks_.end() || completion_closed_.count(found->second)
      ? completion_block(kind) : found->second;
  completion_text_blocks_[kind] = index;
  const char* field = std::string_view(kind) == "thinking" ? "thinking" : "text";
  Value* content = blocks[index].find(field);
  if (!content) content = &blocks[index].set(field, "");
  content->str_mut().append(text);
  if (cb_.on_delta) cb_.on_delta(kind, text);
}

void StreamAccumulator::handle_completions(const Value& event) {
  const double seconds = event["time_info"]["completion_time"].as_num();
  if (std::isfinite(seconds) && seconds > 0) completion_seconds = seconds;
  if (event["error"].is_object()) {
    error_type = error_code(event["error"]);
    error_message = event["error"]["message"].as_str();
    return;
  }
  const Value& u = event["usage"].is_object() ? event["usage"] : event["x_groq"]["usage"];
  if (u.is_object()) read_usage(u, usage);
  if (done) return;
  for (const Value& choice : event["choices"].items()) {
    if (choice["index"].as_num() != 0 || completion_terminal_) continue;  // serane requests one choice
    const Value& delta = choice["delta"].is_object() ? choice["delta"] : choice["message"];
    completion_text("thinking", delta["reasoning_content"].as_str() + delta["reasoning"].as_str());
    completion_text("text", delta["content"].as_str());
    if (const std::string& refusal = delta["refusal"].as_str(); !refusal.empty()) {
      completion_text("text", refusal);
      stop_reason = "refusal";
    }
    if (delta.find("tool_calls") && !delta["tool_calls"].is_null() && !delta["tool_calls"].is_array())
      return invalid("Expected an array of tool calls");
    for (const Value& call : delta["tool_calls"].items()) {
      if (!well_formed(call)) return invalid("Malformed function delta");
      const Value& function = call["function"];
      size_t key = 0;
      if (!call_number(call, key)) {
        error_type = "invalid_tool_call";
        error_message = "tool call has an invalid index";
        continue;
      }
      auto found = completion_calls_.find(key);
      const size_t index = found == completion_calls_.end() ? completion_block("tool_use") : found->second;
      completion_calls_[key] = index;
      Value& block = blocks[index];
      extend(block, "id", call["id"].as_str());
      extend(block, "name", function["name"].as_str());
      const std::string& arguments = function["arguments"].as_str();
      partial_json_[index] += arguments;
      tool_input(index, block["name"].as_str(), false, arguments);
    }
    const std::string& finish = choice["finish_reason"].as_str();
    if (finish.empty()) continue;
    completion_terminal_ = true;
    stop_reason = stop_reason_for(finish, stop_reason == "refusal", !completion_calls_.empty());
  }
}

void StreamAccumulator::finish_completions() {
  if (done || !completion_terminal_ || !error_type.empty()) return;
  if (!identified(completion_calls_, blocks)) {
    error_type = "invalid_tool_call";
    error_message = "tool calls must have unique ids and nonempty function names";
    return;
  }
  for (const auto& [number, index] : completion_calls_) {
    std::string problem;
    Value input = parse_arguments(partial_json_[index], problem);
    if (stop_reason != "tool_use") problem = "tool call did not finish normally";
    if (!problem.empty()) input_errors[index] = problem;
    blocks[index].set("input", std::move(input));
  }
  put_in_call_order(completion_calls_, blocks, input_errors);
  for (size_t i = 0; i < blocks.size(); ++i)
    if (completion_closed_.insert(i).second && cb_.on_block_stop) cb_.on_block_stop(blocks[i]);
  done = true;
}

void StreamAccumulator::finish() {
  if (api_ == Api::OpenAICompletions) finish_completions();
}

}  // namespace ax
