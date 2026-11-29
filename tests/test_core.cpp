// Unit tests for the JSON codec, SSE parser and stream accumulator.
#include <cstdio>
#include <string>

#include "http.hpp"
#include "json.hpp"
#include "mcp.hpp"
#include "tools.hpp"
#include <cstdlib>
#include "stream.hpp"

static int failures = 0;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using namespace ax;

static void test_json() {
  auto v = json::parse(R"({"a":1,"b":[true,null,-2.5e3],"c":"x\"\\\n\u00e9\ud83d\ude00","d":{}})");
  CHECK(v["a"].as_num() == 1);
  CHECK(v["b"].at(0).as_bool());
  CHECK(v["b"].at(1).is_null());
  CHECK(v["b"].at(2).as_num() == -2500);
  CHECK(v["c"].as_str() == "x\"\\\n\xC3\xA9\xF0\x9F\x98\x80");
  CHECK(v["d"].is_object());
  CHECK(v["missing"]["deep"].is_null());
  // round trip keeps key order
  CHECK(json::parse(v.dump()).dump() == v.dump());
  CHECK(v.dump().rfind(R"({"a":1,"b":[true,null,-2500],)", 0) == 0);

  json::Value out;
  CHECK(!json::try_parse("{\"a\":", out));
  CHECK(!json::try_parse("{\"a\":1}x", out));
  CHECK(!json::try_parse("\"raw\ncontrol\"", out));
  CHECK(!json::try_parse("01", out));

  // invalid UTF-8 is replaced, never emitted raw
  std::string bad = "ok\xFF\xC3";
  CHECK(json::Value(bad).dump() == "\"ok\xEF\xBF\xBD\xEF\xBF\xBD\"");
  CHECK(json::Value(std::string("\x01", 1)).dump() == "\"\\u0001\"");
}

static void test_sse_and_stream() {
  StreamAccumulator acc{StreamCallbacks{}};
  SseParser sse([&](std::string_view e, std::string_view d) { acc.handle(e, d); });
  std::string stream =
      "event: message_start\r\ndata: {\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":10,\"cache_read_input_tokens\":7}}}\r\n\r\n"
      "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"thinking\",\"thinking\":\"\",\"signature\":\"\"}}\n\n"
      "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"hmm\"}}\n\n"
      "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"signature_delta\",\"signature\":\"SIG\"}}\n\n"
      "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
      ": a comment\n\n"
      "event: ping\ndata: {\"type\":\"ping\"}\n\n"
      "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\",\"id\":\"t1\",\"name\":\"bash\",\"input\":{}}}\n\n"
      "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"comm\"}}\n\n"
      "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"and\\\": \\\"ls\\\"}\"}}\n\n"
      "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
      "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":2,\"content_block\":{\"type\":\"tool_use\",\"id\":\"t2\",\"name\":\"bash\",\"input\":{}}}\n\n"
      "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":2,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"command\\\": \\\"l\"}}\n\n"
      "event: content_block_stop\ndata: {\"type\":\"content_block_stop\",\"index\":2}\n\n"
      "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":42}}\n\n"
      "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
  // feed in awkward 7-byte chunks to exercise buffering
  for (size_t i = 0; i < stream.size(); i += 7) sse.feed(std::string_view(stream).substr(i, 7));

  CHECK(acc.done);
  CHECK(acc.stop_reason == "tool_use");
  CHECK(acc.usage.input == 10 && acc.usage.cache_read == 7 && acc.usage.output == 42);
  CHECK(acc.blocks.size() == 3);
  CHECK(acc.blocks[0]["thinking"].as_str() == "hmm");
  CHECK(acc.blocks[0]["signature"].as_str() == "SIG");
  CHECK(acc.blocks[1]["input"]["command"].as_str() == "ls");
  CHECK(acc.input_errors.count(1) == 0);
  CHECK(acc.input_errors.count(2) == 1);  // truncated input must not run
}

static void test_mcp_config() {
  setenv("AX_TEST_TOKEN", "abc", 1);
  std::string err;
  auto servers = parse_mcp_config(R"({"mcpServers": {
    "a": {"command": "npx", "args": ["-y", "pkg"], "env": {"K": "${AX_TEST_TOKEN}", "D": "${AX_MISSING:-dflt}"}},
    "b": {"type": "http", "url": "https://x/mcp", "headers": {"Authorization": "Bearer ${AX_TEST_TOKEN}"}},
    "c": {"command": "x", "disabled": true}
  }})", "test", err);
  CHECK(err.empty());
  CHECK(servers.size() == 2);
  CHECK(servers[0].name == "a" && servers[0].args.size() == 2);
  CHECK(servers[0].env[0].second == "abc" && servers[0].env[1].second == "dflt");
  CHECK(servers[1].type == "http" && servers[1].headers[0].second == "Bearer abc");
  auto vscode = parse_mcp_config(R"({"servers": {"v": {"command": "y"}}})", "test", err);
  CHECK(vscode.size() == 1 && vscode[0].command == "y");
}

static void test_bash_rules() {
  for (const char* ok : {"ls -la", "rg -n foo src", "git status", "git diff HEAD~1 -- src", "cat a.txt | wc -l",
                         "find . -name '*.cpp'", "git log --oneline -5", "grep -r 'x|y' .", "echo '$(not run)'", "git branch",
                         "/bin/ls", "head -n 20 README.md"})
    if (!is_read_only_command(ok)) { std::fprintf(stderr, "should be read-only: %s\n", ok); ++failures; }
  for (const char* bad : {"rm keep.txt", "ls; rm x", "ls && rm x", "echo hi > f", "cat $(whoami)", "ls `pwd`",
                          "find . -delete", "find . -exec rm {} \\;", "git commit -m x", "git branch -D main",
                          "git diff --output=x", "FOO=1 ls", "sort -o out in", "rg --pre sh x", "ls\nrm x",
                          "ls &", "echo \"$(id)\"", "echo 'unterminated", "python3 x.py", "git push", "", "sed -i s/a/b/ f"})
    if (is_read_only_command(bad)) { std::fprintf(stderr, "should need approval: %s\n", bad); ++failures; }
  auto cmd = [](const char* c) { return json::Value(json::Object{{"command", c}}); };
  CHECK(always_key("bash", cmd("git commit -m 'x y'")) == "bash:git commit");
  CHECK(always_key("bash", cmd("npm test")) == "bash:npm test");
  CHECK(always_key("bash", cmd("make")) == "bash:make");
  CHECK(always_key("bash", cmd("git commit -m x && git push")).empty());  // chained: never remembered
  CHECK(always_covers("bash:git commit", "bash", cmd("git commit --amend")));
  CHECK(!always_covers("bash:git commit", "bash", cmd("git commit -m x; rm -rf /")));
  CHECK(!always_covers("bash:git commit", "bash", cmd("git push")));
  CHECK(always_key("edit_file", json::Value(json::Object{})) == "edit_file");
}

static void test_compaction_stream() {
  StreamAccumulator acc{StreamCallbacks{}};
  acc.handle("content_block_start", R"({"type":"content_block_start","index":0,"content_block":{"type":"compaction","content":null}})");
  acc.handle("content_block_delta", R"({"type":"content_block_delta","index":0,"delta":{"type":"compaction_delta","content":"Summary: "}})");
  acc.handle("content_block_delta", R"({"type":"content_block_delta","index":0,"delta":{"type":"compaction_delta","content":"did X."}})");
  acc.handle("content_block_stop", R"({"type":"content_block_stop","index":0})");
  CHECK(acc.blocks.size() == 1 && acc.blocks[0]["content"].as_str() == "Summary: did X.");
}

int main() {
  test_mcp_config();
  test_bash_rules();
  test_compaction_stream();
  test_json();
  test_sse_and_stream();
  if (failures) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::puts("all tests passed");
  return 0;
}
