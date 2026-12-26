// Provider protocols: request bodies, streamed replies, provider settings, images and free-form tools.
#include <initializer_list>
#include <stdexcept>

#include "agent.hpp"
#include "completions.hpp"
#include "expect.hpp"
#include "http.hpp"
#include "image_context.hpp"
#include "provider.hpp"
#include "responses.hpp"
#include "stream.hpp"

using namespace ax;
using expect::has;
using expect::ok;
using json::Array;
using json::Object;
using json::Value;

namespace {

// The value at a path such as "messages/1/content".
Value dig(Value v, std::string_view path) {
  while (!path.empty()) {
    const size_t slash = path.find('/');
    const std::string step(path.substr(0, slash));
    path = slash == path.npos ? std::string_view() : path.substr(slash + 1);
    Value next = step[0] >= '0' && step[0] <= '9' ? v.at(std::stoul(step)) : v[step];
    v = std::move(next);
  }
  return v;
}

struct Field {
  const char *path, *json;
};

void fields(const Value& v, std::initializer_list<Field> wanted,
            std::source_location at = std::source_location::current()) {
  for (const Field& f : wanted)
    ok(dig(v, f.path).dump() == json::parse(f.json).dump(), std::string(f.path) + " should be " + f.json, at);
}

void absent(const Value& v, std::initializer_list<const char*> keys,
            std::source_location at = std::source_location::current()) {
  for (const char* key : keys) ok(!v.find(key), std::string(key) + " should be left out", at);
}

void feed(StreamAccumulator& acc, const std::string& chunk) { acc.handle("", chunk); }

// ---- Chat Completions requests

const char* kReadFile =
    R"([{"name":"read_file","description":"Read","input_schema":{"type":"object","properties":{"path":{"type":"string"}}}}])";

const char* kHistory = R"([
  {"role":"user","content":[{"type":"text","text":"hello"}]},
  {"role":"assistant","model":"coder","content":[{"type":"thinking","thinking":"plan"},{"type":"text","text":"Reading"},
    {"type":"tool_use","id":"a","name":"read_file","input":{"path":"a"}},
    {"type":"tool_use","id":"b","name":"read_file","input":{"path":"b"}}]},
  {"role":"user","content":[{"type":"tool_result","tool_use_id":"a","content":"one"},
    {"type":"tool_result","tool_use_id":"b","is_error":true,"content":[{"type":"text","text":"missing"}]}]}
])";

CompletionsRequest coder_request() {
  CompletionsRequest req{"coder", "high", 4096, true, false, false};
  req.compat.reasoning_effort = req.compat.reasoning_replay = true;
  return req;
}

Value completions(const CompletionsRequest& req, const Array& history, size_t end) {
  return completions_body(req, "SYSTEM", json::parse(kReadFile), history, end);
}

void conversion() {
  const Array history = json::parse(kHistory).items();
  const Value body = completions(coder_request(), history, history.size());
  fields(body, {{"model", R"("coder")"},
                {"max_tokens", "4096"},
                {"stream_options/include_usage", "true"},
                {"reasoning_effort", R"("high")"},
                {"messages/0/role", R"("system")"},
                {"messages/1/content", R"("hello")"},
                {"messages/2/reasoning_content", R"("plan")"},
                {"messages/2/content", R"("Reading")"},
                {"messages/2/tool_calls/0/function/arguments", R"("{\"path\":\"a\"}")"},
                {"messages/3/role", R"("tool")"},
                {"messages/3/tool_call_id", R"("a")"},
                {"messages/4/content", R"("[failed]\nmissing")"},
                {"tools/0/function/parameters/type", R"("object")"}});
  ok(body["messages"].size() == 5 && body["messages"].at(2)["tool_calls"].size() == 2, "five messages, two calls");
  absent(body, {"store", "include", "prompt_cache_key", "reasoning"});

  // Separate text blocks, such as serane's notes before the user's words, stay separate.
  const Array notes = json::parse(R"([{"role":"user","content":[{"type":"text","text":"<serane-note>n</serane-note>"},
    {"type":"text","text":"Fix it"}]}])").items();
  fields(completions(coder_request(), notes, 1), {{"messages/1/content", R"("<serane-note>n</serane-note>\n\nFix it")"}});
}

void compatibility_settings() {
  const Array history = json::parse(kHistory).items();
  CompletionsRequest req = coder_request();
  req.model = "other";
  req.compat.max_tokens_field = "max_completion_tokens";
  req.compat.system_role = "developer";
  req.compat.stream_usage = false;
  req.effort = "default";
  const Value body = completions(req, history, 2);
  absent(body["messages"].at(2), {"reasoning_content"});
  fields(body, {{"max_completion_tokens", "4096"}, {"messages/0/role", R"("developer")"}});
  absent(body, {"max_tokens", "stream_options", "reasoning_effort"});

  req.summarize = true;
  const Value summary = completions(req, history, 1);
  fields(summary, {{"tool_choice", R"("none")"}});
  ok(summary["messages"].size() == 3 &&
         has(summary["messages"].at(2)["content"].as_str(), "summarize this conversation"),
     "asks for a summary");

  const Array compacted =
      json::parse(R"([{"role":"assistant","content":[{"type":"compaction","content":"THE SUMMARY"}]}])").items();
  fields(completions(req, compacted, 1),
         {{"messages/1/role", R"("user")"}, {"messages/1/content", R"("THE SUMMARY")"}});
}

void images() {
  CompletionsRequest req = coder_request();
  const Array result = json::parse(R"([{"role":"user","content":[{"type":"tool_result","tool_use_id":"a","content":[
    {"type":"text","text":"picture"},{"type":"image","source":{"type":"base64","media_type":"image/png","data":"ABC"}}]}]}])").items();
  const std::string text_only = completions(req, result, 1).dump();
  ok(has(text_only, "text only") && !has(text_only, "ABC"), "a text model gets a note, not the picture");

  const Array direct = json::parse(R"([{"role":"user","content":[{"type":"image"}]}])").items();
  bool rejected = false;
  try {
    completions(req, direct, 1);
  } catch (const std::invalid_argument&) {
    rejected = true;
  }
  ok(rejected, "the user's own image can't go to a text model");

  req.images = true;
  fields(completions(req, result, 1),
         {{"messages/1/role", R"("tool")"}, {"messages/2/content/1/image_url/url", R"("data:image/png;base64,ABC")"}});
}

void only_recent_images_are_sent() {
  Array history;
  for (const char* data : {"old", "one", "two", "two"}) {
    Value image(Object{{"type", "image"}, {"source", Value(Object{{"data", data}})}});
    Value result(Object{{"type", "tool_result"}, {"content", Value(Array{image})}});
    history.emplace_back(Object{{"role", "user"}, {"content", Value(Array{result})}});
  }
  const std::string original = Value(history).dump();
  ImageContext projected(history, history.size());
  const char* shown[] = {"omitted", "one", "omitted", "two"};
  for (size_t i = 0; i < 4; ++i) ok(has(projected[i].dump(), shown[i]), shown[i]);
  ImageContext prefix(history, 2);
  ok(has(prefix[0].dump(), "old") && Value(history).dump() == original, "history itself is untouched");
}

// ---- Chat Completions streams

StreamAccumulator completions_stream(std::initializer_list<const char*> chunks) {
  StreamAccumulator acc({}, Api::OpenAICompletions);
  for (const char* chunk : chunks) feed(acc, chunk);
  return acc;
}

const char* kByteByByte =
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":\"plan\"}}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hello\"}}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":1,\"id\":\"b\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\"}},{\"index\":0,\"id\":\"a\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\"}}]}}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\\\"a\\\"}\"}},{\"index\":1,\"function\":{\"arguments\":\"\\\"b\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":9,\"prompt_tokens_details\":{\"cached_tokens\":60}},\"time_info\":{\"completion_time\":0.5}}\n\n"
    "data: [DONE]\n\n";

void streamed_reply() {
  std::string text, thinking;
  int starts = 0, stops = 0;
  std::vector<std::string> boundaries;
  StreamCallbacks callbacks{
      [&](const Value& b) { ++starts, boundaries.push_back("start " + b["type"].as_str()); },
      [&](std::string_view kind, std::string_view delta) { (kind == "text" ? text : thinking) += delta; },
      [&](const Value& b) { ++stops, boundaries.push_back("stop " + b["type"].as_str()); }};
  StreamAccumulator acc(callbacks, Api::OpenAICompletions);
  SseParser sse([&](std::string_view e, std::string_view d) { acc.handle(e, d); });
  for (const char* c = kByteByByte; *c; ++c) sse.feed(std::string_view(c, 1));

  ok(acc.done && acc.error_type.empty() && acc.stop_reason == "tool_use", "finished for tools");
  expect::require(acc.blocks.size() == 4 && starts == 4 && boundaries.size() >= 3, "four blocks");
  ok(starts == stops && text == "hello" && thinking == "plan", "each started block stops");
  ok(boundaries[0] == "start thinking" && boundaries[1] == "stop thinking" && boundaries[2] == "start text",
     "one block at a time");
  ok(acc.blocks[2]["id"].as_str() == "a" && dig(acc.blocks[2], "input/path").as_str() == "a", "first call");
  ok(dig(acc.blocks[3], "input/path").as_str() == "b" && acc.input_errors.empty(), "second call");
  ok(acc.usage.input == 40 && acc.usage.cache_read == 60 && acc.usage.output == 9, "usage");
  ok(acc.completion_seconds == 0.5, "completion time");
}

void stream_endings() {
  auto clean = completions_stream({R"({"choices":[{"delta":{"content":"all at once"},"finish_reason":"stop"}]})"});
  ok(!clean.done, "leaves time for a trailing usage-only chunk");
  feed(clean, R"({"usage":{"prompt_tokens":99,"completion_tokens":10,"prompt_cache_hit_tokens":55}})");
  clean.finish();
  ok(clean.done && clean.usage.input == 44 && clean.usage.cache_read == 55, "which is counted");

  auto early = completions_stream({R"({"choices":[{"delta":{"content":"unfinished"}}]})", "[DONE]"});
  early.finish();
  ok(!early.done, "no finish reason, not done");

  auto truncated = completions_stream(
      {R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"x","function":{"name":"bash","arguments":"{}"}}]},"finish_reason":"length"}]})"});
  truncated.finish();
  ok(truncated.done && truncated.stop_reason == "max_tokens" && !truncated.input_errors.empty(), "a cut-off call");

  auto missing_id = completions_stream(
      {R"({"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"name":"bash","arguments":"{}"}}]},"finish_reason":"tool_calls"}]})"});
  missing_id.finish();
  ok(!missing_id.done && missing_id.error_type == "invalid_tool_call", "a call without an id");

  auto refusal = completions_stream({R"({"choices":[{"delta":{"refusal":"no"},"finish_reason":"content_filter"}]})"});
  refusal.finish();
  ok(refusal.done && refusal.stop_reason == "refusal" && refusal.blocks[0]["text"].as_str() == "no", "a refusal");

  auto error = completions_stream({R"({"error":{"code":"rate_limit_exceeded","message":"wait"}})"});
  ok(!error.done && error.error_type == "rate_limit_exceeded" && error.error_message == "wait", "an error");
  feed(error, "not JSON");
  ok(error.error_type == "rate_limit_exceeded", "the first failure is kept");
}

void unusable_arguments() {
  for (const char* raw : {"[]", "{broken"}) {
    Value call(Object{{"index", 0}, {"id", "x"}, {"function", Value(Object{{"name", "bash"}, {"arguments", raw}})}});
    Value choice(Object{{"delta", Value(Object{{"tool_calls", Value(Array{call})}})}, {"finish_reason", "tool_calls"}});
    auto broken = completions_stream({});
    feed(broken, Value(Object{{"choices", Value(Array{choice})}}).dump());
    feed(broken, "[DONE]");
    ok(broken.done && broken.input_errors.size() == 1 && broken.blocks[0]["input"].is_object(), raw);
  }
}

// ---- What no API may accept

void invalid(const StreamAccumulator& acc, std::source_location at = std::source_location::current()) {
  ok(!acc.done && acc.error_type == "invalid_response", "should be an invalid response", at);
}

void broken_replies() {
  for (auto api : {Api::OpenAICompletions, Api::AnthropicMessages, Api::OpenAIResponses}) {
    StreamAccumulator broken({}, api);
    for (const char* chunk :
         {"{broken", R"({"type":"message_stop"})", R"({"type":"response.completed","response":{"output":[]}})"})
      feed(broken, chunk);
    invalid(broken);
  }
  StreamAccumulator no_id({}, Api::OpenAIResponses);
  feed(no_id, R"({"type":"response.completed","response":{"output":[{"type":"function_call","name":"read_file","arguments":"{}"}]}})");
  invalid(no_id);

  StreamAccumulator conflict({}, Api::OpenAIResponses);
  feed(conflict, R"({"type":"response.output_item.done","output_index":0,"item":{"type":"function_call","id":"i","name":"one","call_id":"a","arguments":"{}"}})");
  feed(conflict, R"({"type":"response.completed","response":{"output":[{"type":"function_call","id":"i","name":"two","call_id":"a","arguments":"{}"}]}})");
  invalid(conflict);

  for (bool corrupt : {false, true}) {
    StreamAccumulator tool({});
    feed(tool, R"({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"a","name":"test","input":{}}})");
    if (corrupt) {
      feed(tool, "{broken");
      feed(tool, R"({"type":"content_block_stop","index":0})");
    }
    feed(tool, R"({"type":"message_delta","delta":{"stop_reason":"tool_use"}})");
    feed(tool, R"({"type":"message_stop"})");
    invalid(tool);
  }
}

// However much of a Responses reply was streamed before the end, it is shown once.
void shown_once() {
  for (int streamed : {0, 1, 2}) {
    std::string shown;
    int starts = 0, stops = 0;
    StreamAccumulator acc({[&](auto&) { ++starts; }, [&](auto, auto d) { shown += d; }, [&](auto&) { ++stops; }},
                          Api::OpenAIResponses);
    if (streamed > 0) {
      feed(acc, R"({"type":"response.output_item.done","output_index":0,"item":{"id":"r","type":"reasoning"}})");
      feed(acc, R"({"type":"response.output_text.delta","output_index":1,"item_id":"m","delta":"hel"})");
    }
    if (streamed > 1)
      feed(acc, R"({"type":"response.output_item.done","output_index":1,"item":{"id":"m","type":"message","content":[{"text":"hello"}]}})");
    feed(acc, R"({"type":"response.completed","response":{"output":[{"type":"reasoning","id":"r"},{"id":"m","type":"message","content":[{"text":"hello"}]}]}})");
    ok(acc.done && acc.error_type.empty() && acc.blocks.size() == 2 && shown == "hello" && starts == 2 && stops == 2,
       "streamed up to step " + std::to_string(streamed));
  }
}

// ---- Provider settings

const char* kLocal = R"({"providers":{"local":{
  "name":"Local","api":"openai-completions","baseUrl":"http://localhost:1234/v1/","requiresKey":false,
  "models":[{"id":"coder","contextWindow":32768,"maxTokens":4096,"reasoning":true,"images":true}],
  "headers":{"X-Gateway-Key":"$MY_GATEWAY_TOKEN"},
  "compat":{"streamUsage":false,"reasoningEffort":true,"maxTokensField":"max_completion_tokens"}
}}})";

const char* kRefusedSettings[] = {
    R"({"providers":{"new":{"api":"unknown","baseUrl":"http://localhost","requiresKey":false,"models":[{"id":"m"}]}}})",
    R"({"providers":{"new":{"baseUrl":"http://localhost","requiresKey":false,"models":[{"id":"m"}]}}})",
    R"({"providers":{"new":{"api":"openai-completions","baseUrl":"file:///tmp/x","requiresKey":false,"models":[{"id":"m"}]}}})",
    R"({"providers":{"local":{"models":[{"id":"bad","contextWindow":0}]}}})",
    R"({"providers":{"local":{"models":[{"id":"bad","maxTokens":1.5}]}}})",
    R"({"providers":{"local":{"models":[{"id":"bad","contextWindow":1000,"maxTokens":2000}]}}})",
    R"({"providers":{"local":{"models":[{"id":"bad"},{"id":"bad"}]}}})",
    R"({"providers":{"local":{"baseUrl":"http://changed"},"bad":{"api":"unknown"}}})",
    R"({"providers":{"chatgpt":{"baseUrl":"http://changed"}}})",
    R"({"providers":{"codex":{}}})",
    R"({"providers":{"local":{"headers":{"Authorization":"secret"}}}})",
    R"({"providers":{"local":{"headers":{"X-Key":"!command"},"compat":{"streamUsage":"no"}}}})",
    R"({"providers":{"local":{"headers":{"X-Key":"$INVALID-NAME"}}}})",
    R"({"providers":{"local":{"apiKeyEnv":"KEY; echo x"}}})",
    R"({"providers":{"local":{"compat":{"maxTokensField":"model"}}}})",
    R"({"providers":{"local":{"typo":true}}})",
    R"({"providers":{"local":{"name":"a","name":"b"}}})"};

bool merge(std::vector<Provider>& list, const char* config) {
  std::string error;
  const bool merged = merge_provider_config(list, json::parse(config), error);
  if (!merged) ok(!error.empty(), std::string("a refusal says why: ") + config);
  return merged;
}

void settings_merge() {
  std::vector<Provider> list;
  expect::require(merge(list, kLocal) && list.size() == 1 && !list[0].models.empty(), "a provider is added");
  ok(list[0].api == Api::OpenAICompletions && !list[0].requires_key, "api and key");
  ok(list[0].base_url == "http://localhost:1234/v1" && list[0].models[0].context_window == 32768, "address, window");
  ok(!list[0].completions.stream_usage && list[0].models[0].images && list[0].models[0].reasoning, "abilities");

  ok(merge(list, R"({"providers":{"local":{"models":[{"id":"coder","maxTokens":8192},{"id":"new"}],"defaultModel":"new"}}})"),
     "a later file adds to it");
  expect::require(list[0].models.size() == 2, "two models");
  ok(list[0].models[0].id == "new" && list[0].models[1].max_tokens == 8192, "default first, limits updated");
  ok(list[0].models[1].context_window == 32768 && list[0].models[1].images, "the rest is kept");

  const std::string address = list[0].base_url;
  for (const char* config : kRefusedSettings)
    ok(!merge(list, config) && list.size() == 1 && list[0].base_url == address, config);
}

// anthropic-messages providers take their own compat fields, which default to what Anthropic's API takes,
// except refusal fallbacks, which only Anthropic offers.
void messages_providers() {
  std::vector<Provider> list;
  expect::require(merge(list, R"({"providers":{"proxy":{"api":"anthropic-messages",
    "baseUrl":"https://proxy.example","apiKeyEnv":"PROXY_KEY","models":[{"id":"kimi"}],
    "compat":{"cacheControl":false,"thinking":false}}}})") && !list.empty(), "a proxy is added");
  ok(!list[0].messages.cache_control && !list[0].messages.thinking, "what was turned off");
  ok(list[0].messages.effort && !list[0].messages.fallbacks, "the defaults");
  ok(!merge(list, R"({"providers":{"proxy":{"compat":{"streamUsage":false}}}})"), "not a completions field");
  ok(!merge(list, R"({"providers":{"r":{"api":"openai-responses",
    "baseUrl":"https://r.example","requiresKey":false,"models":[{"id":"m"}],"compat":{"thinking":false}}}})"),
     "not a responses field");

  const Provider* anthropic = find_provider("anthropic");
  ok(anthropic && anthropic->messages.fallbacks && anthropic->messages.cache_control, "Anthropic itself");
  Api api;
  ok(parse_api("openai-completions", api) && request_path(api) == "/chat/completions", "a known api");
  ok(!parse_api("garbage", api), "an unknown one");
  ok(providers().size() >= 9, "the built-in providers");
}

// ---- Free-form (custom) tools on the Responses API

const char* kPatchAndBash = R"([
  {"name":"apply_patch","description":"Patch","input_schema":{"type":"object","properties":{"patch":{"type":"string","description":"The whole patch"}}}},
  {"name":"bash","description":"Run","input_schema":{"type":"object","properties":{"command":{"type":"string"}}}}])";

ResponsesRequest astra_request() {
  ResponsesRequest req;
  req.model = "gpt-6.3-astra";
  req.effort = "default";
  req.custom_tools = true;
  return req;
}

void custom_tool_offers() {
  const Value tools = json::parse(kPatchAndBash);
  ResponsesRequest req = astra_request();
  const Value body = responses_body(req, "", tools);
  fields(body, {{"tools/0/type", R"("custom")"}, {"tools/0/format/type", R"("text")"}, {"tools/1/type", R"("function")"}});
  ok(has(dig(body, "tools/0/description").as_str(), "The input is the whole patch, as raw text"), "says what to send");
  req.custom_tools = false;
  fields(responses_body(req, "", tools), {{"tools/0/type", R"("function")"}});
  ok(tools_item(req, tools).is_null(), "no tools item outside lite");

  // Off for every model: it cost requests (one call per response) without a measured gain.
  ok(!model_info("chatgpt", "gpt-6-luna").responses_lite && !model_info("openai", "gpt-6-luna").responses_lite, "lite");
  ok(model_info("chatgpt", "gpt-6.3-astra").custom_tools && model_info("openai", "gpt-5").custom_tools, "custom");
  ok(!model_info("xai", "grok-5").custom_tools && !model_info("openai", "gpt-oss-120b").custom_tools, "not custom");
}

// Lite: the tools go in the input under the default namespace, reasoning is kept from every turn, one call a time.
void lite_requests() {
  const Value tools = json::parse(kPatchAndBash);
  ResponsesRequest req = astra_request();
  req.lite = true;
  req.verbosity = "low";
  const Value lite = responses_body(req, "", tools);
  absent(lite, {"tools"});
  ok(!lite["parallel_tool_calls"].as_bool(true), "one call at a time");
  fields(lite, {{"reasoning/context", R"("all_turns")"}, {"text/verbosity", R"("low")"}});
  absent(lite["reasoning"], {"effort"});

  req.effort = "medium";
  const Value medium = responses_body(req, "", tools);
  fields(medium, {{"reasoning/effort", R"("medium")"},
                  {"reasoning/context", R"("all_turns")"},
                  {"include/0", R"("reasoning.encrypted_content")"}});
  absent(medium["reasoning"], {"summary"});
  fields(tools_item(req, tools), {{"type", R"("additional_tools")"},
                                  {"role", R"("developer")"},
                                  {"tools/0/type", R"("namespace")"},
                                  {"tools/0/name", R"("functions")"},
                                  {"tools/0/tools/0/type", R"("custom")"}});
  ok(tools_item(req, json::parse("[]")).is_null(), "nothing to offer");
}

Value assistant_turn(const Value& content, Value items) {
  return Value(Object{{"role", "assistant"}, {"model", "gpt-6.3-astra"}, {"content", content}, {"items", std::move(items)}});
}

// A call and its result, as the next request writes them.
Array written(const Value& call, bool custom) {
  const Value result = json::parse(R"({"role":"user","content":[{"type":"tool_result","tool_use_id":"c1","content":"done"}]})");
  Array out;
  InputWriter writer("gpt-6.3-astra", custom);
  writer.append(call, out);
  writer.append(result, out);
  return out;
}

void custom_calls_and_history() {
  const std::string patch = "*** Begin Patch\n\"q\"\n";
  // The raw text becomes the parameter of an ordinary tool_use.
  StreamAccumulator acc({}, Api::OpenAIResponses);
  feed(acc, R"({"type":"response.completed","response":{"output":[{"type":"custom_tool_call","id":"ctc_1","call_id":"c1","name":"apply_patch","input":"*** Begin Patch\n\"q\"\n"}]}})");
  expect::require(acc.done && acc.stop_reason == "tool_use" && acc.blocks.size() == 1, "a custom call");
  ok(acc.input_errors.empty() && dig(acc.blocks[0], "input/patch").as_str() == patch, "its text");
  ok(acc.blocks[0]["id"].as_str() == "c1", "its id");

  StreamAccumulator unknown({}, Api::OpenAIResponses);
  feed(unknown, R"({"type":"response.completed","response":{"output":[{"type":"custom_tool_call","call_id":"c","name":"bash","input":"ls"}]}})");
  ok(unknown.done && unknown.input_errors.count(0), "a tool that wasn't offered that way");

  // History keeps the call as it came; each request writes it, and its output, the way it offers the tool.
  const Value content = json::parse(R"([{"type":"tool_use","id":"c1","name":"apply_patch","input":{"patch":"P"}}])");
  const Value reply = assistant_turn(content, Value(acc.items));
  const Array custom = written(reply, true);
  expect::require(custom.size() == 2, "call and output");
  fields(custom[0], {{"type", R"("custom_tool_call")"}});
  fields(custom[1], {{"type", R"("custom_tool_call_output")"}});

  const Array function = written(reply, false);
  expect::require(function.size() == 2, "call and output");
  fields(function[0], {{"type", R"("function_call")"}});
  absent(function[0], {"id"});
  ok(json::parse(function[0]["arguments"].as_str())["patch"].as_str() == patch, "arguments as JSON");
  fields(function[1], {{"type", R"("function_call_output")"}, {"call_id", R"("c1")"}});

  // A function call from before is written as a custom call when the tool is now offered as one.
  const Value old = assistant_turn(content, json::parse(
      R"([{"type":"function_call","id":"fc_1","call_id":"c1","name":"apply_patch","arguments":"{\"patch\":\"P\"}"}])"));
  const Array upgraded = written(old, true);
  expect::require(upgraded.size() == 2, "call and output");
  fields(upgraded[0], {{"type", R"("custom_tool_call")"}, {"input", R"("P")"}});
  absent(upgraded[0], {"id"});
  fields(upgraded[1], {{"type", R"("custom_tool_call_output")"}});
}

}  // namespace

int main() {
  return expect::run("provider protocol", {{"custom tool offers", custom_tool_offers},
                                           {"lite requests", lite_requests},
                                           {"custom calls", custom_calls_and_history},
                                           {"recent images", only_recent_images_are_sent},
                                           {"broken replies", broken_replies},
                                           {"shown once", shown_once},
                                           {"conversion", conversion},
                                           {"compatibility", compatibility_settings},
                                           {"images", images},
                                           {"streamed reply", streamed_reply},
                                           {"stream endings", stream_endings},
                                           {"unusable arguments", unusable_arguments},
                                           {"provider settings", settings_merge},
                                           {"messages providers", messages_providers}});
}
