#include "agent.hpp"
#include "completions.hpp"
#include "http.hpp"
#include "image_context.hpp"
#include "provider.hpp"
#include "responses.hpp"
#include "stream.hpp"

#include <cstdio>
#include <stdexcept>

using namespace ax;
using json::Array;
using json::Object;
using json::Value;

static int failures = 0;
#define CHECK(test) do { if (!(test)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #test); ++failures; } } while (0)

static void test_conversion() {
  const Value tools = json::parse(R"([{"name":"read_file","description":"Read","input_schema":{"type":"object","properties":{"path":{"type":"string"}}}}])");
  const Array history = json::parse(R"([
    {"role":"user","content":[{"type":"text","text":"hello"}]},
    {"role":"assistant","model":"coder","content":[{"type":"thinking","thinking":"plan"},{"type":"text","text":"Reading"},
      {"type":"tool_use","id":"a","name":"read_file","input":{"path":"a"}},
      {"type":"tool_use","id":"b","name":"read_file","input":{"path":"b"}}]},
    {"role":"user","content":[{"type":"tool_result","tool_use_id":"a","content":"one"},
      {"type":"tool_result","tool_use_id":"b","is_error":true,"content":[{"type":"text","text":"missing"}]}]}
  ])").items();
  CompletionsRequest req{"coder", "high", 4096, true, false, false};
  req.compat.reasoning_effort = req.compat.reasoning_replay = true;
  Value body = completions_body(req, "SYSTEM", tools, history, history.size());
  CHECK(body["model"].as_str() == "coder" && body["max_tokens"].as_num() == 4096);
  CHECK(body["stream_options"]["include_usage"].as_bool() && body["reasoning_effort"].as_str() == "high");
  const auto& messages = body["messages"];
  CHECK(messages.size() == 5 && messages.at(0)["role"].as_str() == "system");
  CHECK(messages.at(1)["content"].as_str() == "hello" && messages.at(2)["reasoning_content"].as_str() == "plan");
  CHECK(messages.at(2)["tool_calls"].size() == 2 && messages.at(2)["content"].as_str() == "Reading");
  CHECK(messages.at(2)["tool_calls"].at(0)["function"]["arguments"].as_str() == "{\"path\":\"a\"}");
  CHECK(messages.at(3)["role"].as_str() == "tool" && messages.at(3)["tool_call_id"].as_str() == "a");
  CHECK(messages.at(4)["content"].as_str() == "[failed]\nmissing");
  CHECK(body["tools"].at(0)["function"]["parameters"]["type"].as_str() == "object");
  CHECK(!body.find("store") && !body.find("include") && !body.find("prompt_cache_key") && !body.find("reasoning"));

  // Separate text blocks, such as pikachu's notes before the user's words, stay separate.
  const Array notes = json::parse(R"([{"role":"user","content":[{"type":"text","text":"<pikachu-note>n</pikachu-note>"},
    {"type":"text","text":"Fix it"}]}])").items();
  CHECK(completions_body(req, "SYSTEM", tools, notes, 1)["messages"].at(1)["content"].as_str() == "<pikachu-note>n</pikachu-note>\n\nFix it");

  req.model = "other";
  req.compat.max_tokens_field = "max_completion_tokens";
  req.compat.system_role = "developer";
  req.compat.stream_usage = false;
  req.effort = "default";
  body = completions_body(req, "SYSTEM", tools, history, 2);
  CHECK(!body["messages"].at(2).find("reasoning_content"));
  CHECK(body["max_completion_tokens"].as_num() == 4096 && !body.find("max_tokens"));
  CHECK(body["messages"].at(0)["role"].as_str() == "developer" && !body.find("stream_options") && !body.find("reasoning_effort"));

  req.summarize = true;
  body = completions_body(req, "SYSTEM", tools, history, 1);
  CHECK(body["tool_choice"].as_str() == "none" && body["messages"].size() == 3);
  CHECK(body["messages"].at(2)["content"].as_str().find("summarize this conversation") != std::string::npos);
  Array compacted = json::parse(R"([{"role":"assistant","content":[{"type":"compaction","content":"THE SUMMARY"}]}])").items();
  body = completions_body(req, "SYSTEM", tools, compacted, 1);
  CHECK(body["messages"].at(1)["role"].as_str() == "user" && body["messages"].at(1)["content"].as_str() == "THE SUMMARY");

  Array images = json::parse(R"([{"role":"user","content":[{"type":"tool_result","tool_use_id":"a","content":[
    {"type":"text","text":"picture"},{"type":"image","source":{"type":"base64","media_type":"image/png","data":"ABC"}}]}]}])").items();
  body = completions_body(req, "SYSTEM", tools, images, 1);
  CHECK(body.dump().find("text only") != std::string::npos && body.dump().find("ABC") == std::string::npos);
  Array direct = json::parse(R"([{"role":"user","content":[{"type":"image"}]}])").items();
  bool rejected = false;
  try { completions_body(req, "SYSTEM", tools, direct, 1); } catch (const std::invalid_argument&) { rejected = true; }
  CHECK(rejected);
  req.images = true;
  body = completions_body(req, "SYSTEM", tools, images, 1);
  CHECK(body["messages"].at(1)["role"].as_str() == "tool");
  CHECK(body["messages"].at(2)["content"].at(1)["image_url"]["url"].as_str() == "data:image/png;base64,ABC");
}

static void feed(StreamAccumulator& acc, const char* chunk) { acc.handle("", chunk); }

static void test_streaming() {
  std::string text, thinking;
  int starts = 0, stops = 0;
  std::vector<std::string> boundaries;
  StreamCallbacks callbacks{
    [&](const Value& b) { ++starts; boundaries.push_back("start " + b["type"].as_str()); },
    [&](std::string_view kind, std::string_view delta) { (kind == "text" ? text : thinking) += delta; },
    [&](const Value& b) { ++stops; boundaries.push_back("stop " + b["type"].as_str()); }
  };
  StreamAccumulator acc(callbacks, Api::OpenAICompletions);
  SseParser sse([&](std::string_view e, std::string_view d) { acc.handle(e, d); });
  const std::string stream =
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":\"plan\"}}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"hello\"}}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":1,\"id\":\"b\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\"}},{\"index\":0,\"id\":\"a\",\"function\":{\"name\":\"read_file\",\"arguments\":\"{\\\"path\\\":\"}}]}}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\\\"a\\\"}\"}},{\"index\":1,\"function\":{\"arguments\":\"\\\"b\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":9,\"prompt_tokens_details\":{\"cached_tokens\":60}},\"time_info\":{\"completion_time\":0.5}}\n\n"
    "data: [DONE]\n\n";
  for (char c : stream) sse.feed(std::string_view(&c, 1));
  CHECK(acc.done && acc.error_type.empty() && acc.stop_reason == "tool_use");
  CHECK(acc.blocks.size() == 4 && starts == stops && starts == 4 && text == "hello" && thinking == "plan");
  CHECK(boundaries[0] == "start thinking" && boundaries[1] == "stop thinking" && boundaries[2] == "start text");
  CHECK(acc.blocks[2]["id"].as_str() == "a" && acc.blocks[2]["input"]["path"].as_str() == "a");
  CHECK(acc.blocks[3]["input"]["path"].as_str() == "b" && acc.input_errors.empty());
  CHECK(acc.usage.input == 40 && acc.usage.cache_read == 60 && acc.usage.output == 9);
  CHECK(acc.completion_seconds == 0.5);

  StreamAccumulator clean({}, Api::OpenAICompletions);
  feed(clean, R"({"choices":[{"delta":{"content":"all at once"},"finish_reason":"stop"}]})");
  CHECK(!clean.done);  // leave time for a trailing usage-only chunk
  feed(clean, R"({"usage":{"prompt_tokens":99,"completion_tokens":10,"prompt_cache_hit_tokens":55}})");
  clean.finish();
  CHECK(clean.done && clean.usage.input == 44 && clean.usage.cache_read == 55);

  StreamAccumulator early({}, Api::OpenAICompletions);
  feed(early, R"({"choices":[{"delta":{"content":"unfinished"}}]})");
  feed(early, "[DONE]");
  early.finish();
  CHECK(!early.done);

  for (const auto& raw : {std::string("[]"), std::string("{broken")}) {
    StreamAccumulator broken({}, Api::OpenAICompletions);
    Value call(Object{{"index", 0}, {"id", "x"}, {"function", Value(Object{{"name", "bash"}, {"arguments", raw}})}});
    Value event(Object{{"choices", Value(Array{Value(Object{{"delta", Value(Object{{"tool_calls", Value(Array{call})}})}, {"finish_reason", "tool_calls"}})})}});
    broken.handle("", event.dump());
    feed(broken, "[DONE]");
    CHECK(broken.done && broken.input_errors.size() == 1 && broken.blocks[0]["input"].is_object());
  }
  StreamAccumulator truncated({}, Api::OpenAICompletions);
  feed(truncated, R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"x","function":{"name":"bash","arguments":"{}"}}]},"finish_reason":"length"}]})");
  truncated.finish();
  CHECK(truncated.done && truncated.stop_reason == "max_tokens" && !truncated.input_errors.empty());

  StreamAccumulator missing_id({}, Api::OpenAICompletions);
  feed(missing_id, R"({"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"name":"bash","arguments":"{}"}}]},"finish_reason":"tool_calls"}]})");
  missing_id.finish();
  CHECK(!missing_id.done && missing_id.error_type == "invalid_tool_call");

  StreamAccumulator refusal({}, Api::OpenAICompletions);
  feed(refusal, R"({"choices":[{"delta":{"refusal":"no"},"finish_reason":"content_filter"}]})");
  refusal.finish();
  CHECK(refusal.done && refusal.stop_reason == "refusal" && refusal.blocks[0]["text"].as_str() == "no");
  StreamAccumulator error({}, Api::OpenAICompletions);
  feed(error, R"({"error":{"code":"rate_limit_exceeded","message":"wait"}})");
  CHECK(!error.done && error.error_type == "rate_limit_exceeded" && error.error_message == "wait");
  feed(error, "not JSON");
  CHECK(error.error_type == "rate_limit_exceeded");  // preserve first failure
}

static void test_configuration() {
  std::vector<Provider> list;
  std::string error;
  const Value config = json::parse(R"({"providers":{"local":{
    "name":"Local","api":"openai-completions","baseUrl":"http://localhost:1234/v1/","requiresKey":false,
    "models":[{"id":"coder","contextWindow":32768,"maxTokens":4096,"reasoning":true,"images":true}],
    "headers":{"X-Gateway-Key":"$MY_GATEWAY_TOKEN"},
    "compat":{"streamUsage":false,"reasoningEffort":true,"maxTokensField":"max_completion_tokens"}
  }}})");
  CHECK(merge_provider_config(list, config, error));
  CHECK(list.size() == 1 && list[0].api == Api::OpenAICompletions && !list[0].requires_key);
  CHECK(list[0].base_url == "http://localhost:1234/v1" && list[0].models[0].context_window == 32768);
  CHECK(!list[0].completions.stream_usage && list[0].models[0].images && list[0].models[0].reasoning);
  CHECK(merge_provider_config(list, json::parse(R"({"providers":{"local":{"models":[{"id":"coder","maxTokens":8192},{"id":"new"}],"defaultModel":"new"}}})"), error));
  CHECK(list[0].models.size() == 2 && list[0].models[0].id == "new" && list[0].models[1].max_tokens == 8192);
  CHECK(list[0].models[1].context_window == 32768 && list[0].models[1].images);
  const auto before = list;
  for (const auto* raw : {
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
    R"({"providers":{"local":{"name":"a","name":"b"}}})"
  }) {
    CHECK(!merge_provider_config(list, json::parse(raw), error));
    CHECK(!error.empty() && list.size() == before.size() && list[0].base_url == before[0].base_url);
  }
  // anthropic-messages providers take their own compat fields, which default to what Anthropic's API takes,
  // except refusal fallbacks, which only Anthropic offers.
  std::vector<Provider> messages_list;
  CHECK(merge_provider_config(messages_list, json::parse(R"({"providers":{"proxy":{"api":"anthropic-messages",
    "baseUrl":"https://proxy.example","apiKeyEnv":"PROXY_KEY","models":[{"id":"kimi"}],
    "compat":{"cacheControl":false,"thinking":false}}}})"), error));
  CHECK(!messages_list[0].messages.cache_control && !messages_list[0].messages.thinking);
  CHECK(messages_list[0].messages.effort && !messages_list[0].messages.fallbacks);
  CHECK(!merge_provider_config(messages_list, json::parse(R"({"providers":{"proxy":{"compat":{"streamUsage":false}}}})"), error));
  CHECK(!merge_provider_config(messages_list, json::parse(R"({"providers":{"r":{"api":"openai-responses",
    "baseUrl":"https://r.example","requiresKey":false,"models":[{"id":"m"}],"compat":{"thinking":false}}}})"), error));
  const Provider* anthropic = find_provider("anthropic");
  CHECK(anthropic && anthropic->messages.fallbacks && anthropic->messages.cache_control);
  Api api;
  CHECK(parse_api("openai-completions", api) && request_path(api) == "/chat/completions");
  CHECK(!parse_api("garbage", api));
  CHECK(providers().size() >= 9);
}

static void test_image_context() {
  Array history;
  for (const char* data : {"old", "one", "two", "two"}) {
    Value image(Object{{"type", "image"}, {"source", Value(Object{{"data", data}})}});
    Value result(Object{{"type", "tool_result"}, {"content", Value(Array{image})}});
    history.emplace_back(Object{{"role", "user"}, {"content", Value(Array{result})}});
  }
  auto original = Value(history).dump();
  ImageContext projected(history, history.size());
  CHECK(projected[0].dump().find("omitted") != std::string::npos);
  CHECK(projected[1].dump().find("one") != std::string::npos);
  CHECK(projected[2].dump().find("omitted") != std::string::npos);
  CHECK(projected[3].dump().find("two") != std::string::npos);
  ImageContext prefix(history, 2);
  CHECK(prefix[0].dump().find("old") != std::string::npos && Value(history).dump() == original);
}

static void test_stream_integrity() {
  for (auto api : {Api::OpenAICompletions, Api::AnthropicMessages, Api::OpenAIResponses}) {
    StreamAccumulator broken({}, api);
    feed(broken, "{broken");
    feed(broken, R"({"type":"message_stop"})");
    feed(broken, R"({"type":"response.completed","response":{"output":[]}})");
    CHECK(!broken.done && broken.error_type == "invalid_response");
  }
  StreamAccumulator bad_id({}, Api::OpenAIResponses);
  feed(bad_id, R"({"type":"response.completed","response":{"output":[{"type":"function_call","name":"read_file","arguments":"{}"}]}})");
  CHECK(!bad_id.done && bad_id.error_type == "invalid_response");
  StreamAccumulator conflict({}, Api::OpenAIResponses);
  feed(conflict, R"({"type":"response.output_item.done","output_index":0,"item":{"type":"function_call","id":"i","name":"one","call_id":"a","arguments":"{}"}})");
  feed(conflict, R"({"type":"response.completed","response":{"output":[{"type":"function_call","id":"i","name":"two","call_id":"a","arguments":"{}"}]}})");
  CHECK(!conflict.done && conflict.error_type == "invalid_response");
  for (bool corrupt : {false, true}) {
    StreamAccumulator tool({});
    feed(tool, R"({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"a","name":"test","input":{}}})");
    if (corrupt) {
      feed(tool, "{broken");
      feed(tool, R"({"type":"content_block_stop","index":0})");
    }
    feed(tool, R"({"type":"message_delta","delta":{"stop_reason":"tool_use"}})");
    feed(tool, R"({"type":"message_stop"})");
    CHECK(!tool.done && tool.error_type == "invalid_response");
  }
  for (int mode : {0, 1, 2}) {
    std::string shown;
    int starts = 0, stops = 0;
    StreamAccumulator acc({[&](auto&){++starts;}, [&](auto, auto d){shown += d;}, [&](auto&){++stops;}}, Api::OpenAIResponses);
    if (mode) {
      feed(acc, R"({"type":"response.output_item.done","output_index":0,"item":{"id":"r","type":"reasoning"}})");
      feed(acc, R"({"type":"response.output_text.delta","output_index":1,"item_id":"m","delta":"hel"})");
    }
    if (mode == 2)
      feed(acc, R"({"type":"response.output_item.done","output_index":1,"item":{"id":"m","type":"message","content":[{"text":"hello"}]}})");
    feed(acc, R"({"type":"response.completed","response":{"output":[{"type":"reasoning","id":"r"},{"id":"m","type":"message","content":[{"text":"hello"}]}]}})");
    CHECK(acc.done && acc.error_type.empty() && acc.blocks.size() == 2 && shown == "hello" && starts == 2 && stops == 2);
  }
}

static void test_custom_tools() {
  const Value tools = json::parse(R"([
    {"name":"apply_patch","description":"Patch","input_schema":{"type":"object","properties":{"patch":{"type":"string","description":"The whole patch"}}}},
    {"name":"bash","description":"Run","input_schema":{"type":"object","properties":{"command":{"type":"string"}}}}])");
  ResponsesRequest req;
  req.model = "gpt-6.3-astra";
  req.effort = "default";
  req.custom_tools = true;
  Value body = responses_body(req, "", tools);
  CHECK(body["tools"].at(0)["type"].as_str() == "custom" && body["tools"].at(0)["format"]["type"].as_str() == "text");
  CHECK(body["tools"].at(0)["description"].as_str().find("The input is the whole patch, as raw text") != std::string::npos);
  CHECK(body["tools"].at(1)["type"].as_str() == "function");
  req.custom_tools = false;
  CHECK(responses_body(req, "", tools)["tools"].at(0)["type"].as_str() == "function");
  CHECK(tools_item(req, tools).is_null());

  // Lite: the tools go in the input under the default namespace, reasoning is kept from every turn, one call a time.
  req.custom_tools = true;
  req.lite = true;
  req.verbosity = "low";
  const Value lite = responses_body(req, "", tools);
  CHECK(!lite.find("tools") && !lite["parallel_tool_calls"].as_bool(true));
  CHECK(lite["reasoning"]["context"].as_str() == "all_turns" && !lite["reasoning"].find("effort"));
  CHECK(lite["text"]["verbosity"].as_str() == "low");
  req.effort = "medium";
  const Value medium = responses_body(req, "", tools);
  CHECK(medium["reasoning"]["effort"].as_str() == "medium" && !medium["reasoning"].find("summary"));
  CHECK(medium["reasoning"]["context"].as_str() == "all_turns");
  CHECK(medium["include"].at(0).as_str() == "reasoning.encrypted_content");
  const Value offered = tools_item(req, tools);
  CHECK(offered["type"].as_str() == "additional_tools" && offered["role"].as_str() == "developer");
  CHECK(offered["tools"].at(0)["type"].as_str() == "namespace" && offered["tools"].at(0)["name"].as_str() == "functions");
  CHECK(offered["tools"].at(0)["tools"].at(0)["type"].as_str() == "custom");
  CHECK(tools_item(req, json::parse("[]")).is_null());
  req.lite = false;
  req.verbosity.clear();
  // Off for every model: it cost requests (one call per response) without a measured gain.
  CHECK(!model_info("chatgpt", "gpt-6-luna").responses_lite && !model_info("openai", "gpt-6-luna").responses_lite);
  CHECK(model_info("chatgpt", "gpt-6.3-astra").custom_tools && model_info("openai", "gpt-5").custom_tools);
  CHECK(!model_info("xai", "grok-5").custom_tools && !model_info("openai", "gpt-oss-120b").custom_tools);

  // The raw text becomes the parameter of an ordinary tool_use.
  StreamAccumulator acc({}, Api::OpenAIResponses);
  feed(acc, R"({"type":"response.completed","response":{"output":[{"type":"custom_tool_call","id":"ctc_1","call_id":"c1","name":"apply_patch","input":"*** Begin Patch\n\"q\"\n"}]}})");
  CHECK(acc.done && acc.stop_reason == "tool_use" && acc.blocks.size() == 1 && acc.input_errors.empty());
  CHECK(acc.blocks[0]["input"]["patch"].as_str() == "*** Begin Patch\n\"q\"\n" && acc.blocks[0]["id"].as_str() == "c1");
  StreamAccumulator unknown({}, Api::OpenAIResponses);
  feed(unknown, R"({"type":"response.completed","response":{"output":[{"type":"custom_tool_call","call_id":"c","name":"bash","input":"ls"}]}})");
  CHECK(unknown.done && unknown.input_errors.count(0));

  // History keeps the call as it came; each request writes it, and its output, the way it offers the tool.
  const Value reply(Object{{"role", "assistant"}, {"model", "gpt-6.3-astra"},
                           {"content", json::parse(R"([{"type":"tool_use","id":"c1","name":"apply_patch","input":{"patch":"P"}}])")},
                           {"items", Value(acc.items)}});
  const Value results = json::parse(R"({"role":"user","content":[{"type":"tool_result","tool_use_id":"c1","content":"done"}]})");
  for (bool custom : {true, false}) {
    Array out;
    InputWriter writer("gpt-6.3-astra", custom);
    writer.append(reply, out);
    writer.append(results, out);
    CHECK(out.size() == 2);
    if (custom) {
      CHECK(out[0]["type"].as_str() == "custom_tool_call" && out[1]["type"].as_str() == "custom_tool_call_output");
    } else {
      CHECK(out[0]["type"].as_str() == "function_call" && !out[0].find("id"));
      CHECK(json::parse(out[0]["arguments"].as_str())["patch"].as_str() == "*** Begin Patch\n\"q\"\n");
      CHECK(out[1]["type"].as_str() == "function_call_output" && out[1]["call_id"].as_str() == "c1");
    }
  }
  // A function call from before is written as a custom call when the tool is now offered as one.
  const Value old(Object{{"role", "assistant"}, {"model", "gpt-6.3-astra"}, {"content", reply["content"]},
                         {"items", json::parse(R"([{"type":"function_call","id":"fc_1","call_id":"c1","name":"apply_patch","arguments":"{\"patch\":\"P\"}"}])")}});
  Array out;
  InputWriter writer("gpt-6.3-astra", true);
  writer.append(old, out);
  writer.append(results, out);
  CHECK(out[0]["type"].as_str() == "custom_tool_call" && out[0]["input"].as_str() == "P" && !out[0].find("id"));
  CHECK(out[1]["type"].as_str() == "custom_tool_call_output");
}

int main() {
  test_custom_tools();
  test_image_context();
  test_stream_integrity();
  test_conversion();
  test_streaming();
  test_configuration();
  if (failures) return 1;
  std::puts("all provider protocol tests passed");
}
