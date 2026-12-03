#include "agent.hpp"
#include "completions.hpp"
#include "http.hpp"
#include "provider.hpp"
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

  // Separate text blocks, such as gx's notes before the user's words, stay separate.
  const Array notes = json::parse(R"([{"role":"user","content":[{"type":"text","text":"<ax-note>n</ax-note>"},
    {"type":"text","text":"Fix it"}]}])").items();
  CHECK(completions_body(req, "SYSTEM", tools, notes, 1)["messages"].at(1)["content"].as_str() == "<ax-note>n</ax-note>\n\nFix it");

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
  bool rejected = false;
  try { completions_body(req, "SYSTEM", tools, images, 1); } catch (const std::invalid_argument&) { rejected = true; }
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
    "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":9,\"prompt_tokens_details\":{\"cached_tokens\":60}}}\n\n"
    "data: [DONE]\n\n";
  for (char c : stream) sse.feed(std::string_view(&c, 1));
  CHECK(acc.done && acc.error_type.empty() && acc.stop_reason == "tool_use");
  CHECK(acc.blocks.size() == 4 && starts == stops && starts == 4 && text == "hello" && thinking == "plan");
  CHECK(boundaries[0] == "start thinking" && boundaries[1] == "stop thinking" && boundaries[2] == "start text");
  CHECK(acc.blocks[2]["id"].as_str() == "a" && acc.blocks[2]["input"]["path"].as_str() == "a");
  CHECK(acc.blocks[3]["input"]["path"].as_str() == "b" && acc.input_errors.empty());
  CHECK(acc.usage.input == 40 && acc.usage.cache_read == 60 && acc.usage.output == 9);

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
  CHECK(error.error_type == "invalid_response");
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

int main() {
  test_conversion();
  test_streaming();
  test_configuration();
  if (failures) return 1;
  std::puts("all provider protocol tests passed");
}
