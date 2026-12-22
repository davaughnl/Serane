// What the user sees and waits for while a turn runs: progress, streamed output, markdown, summaries,
// notifications, connecting early and saving in the background.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "agent.hpp"
#include "http.hpp"
#include "notify.hpp"
#include "process.hpp"
#include "responses.hpp"
#include "stream.hpp"
#include "term_markdown.hpp"
#include "term_ui.hpp"
#include "turn_summary.hpp"
#include "undo_queue.hpp"
#include "writing_progress.hpp"

using namespace ax;
using json::Object;
using json::Value;

namespace {
int failures = 0;
#define CHECK(c)                                                          \
  do {                                                                    \
    if (!(c)) {                                                           \
      std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); \
      ++failures;                                                         \
    }                                                                     \
  } while (0)
#define SAME(a, b)                                                                                       \
  do {                                                                                                   \
    const std::string got_ = (a), want_ = (b);                                                           \
    if (got_ != want_) {                                                                                 \
      std::fprintf(stderr, "%s:%d: got\n%s\nwanted\n%s\n", __FILE__, __LINE__, got_.c_str(), want_.c_str()); \
      ++failures;                                                                                        \
    }                                                                                                    \
  } while (0)

// ---- markdown ----

// Styles as letters in brackets: [b:bold]
std::string drawn(const std::string& source, size_t step, int width = 0) {
  std::vector<std::pair<std::string, std::string>> runs;
  TermMarkdown md([&](const std::string& style, std::string_view text) {
    std::string name;
    for (const auto& [code, letter] : std::vector<std::pair<std::string, char>>{
             {ansi::bold, 'b'}, {ansi::italic, 'i'}, {ansi::cyan, 'c'}, {ansi::dim, 'd'}, {ansi::underline, 'u'}})
      if (style.find(code) != std::string::npos) name += letter;
    if (!runs.empty() && runs.back().first == name) runs.back().second += text;
    else runs.emplace_back(name, text);
  }, width);
  for (size_t i = 0; i < source.size(); i += step) md.feed(std::string_view(source).substr(i, step));
  md.finish();
  std::string out;
  for (const auto& [name, text] : runs) out += name.empty() ? text : "[" + name + ":" + text + "]";
  return out;
}

void markdown() {
  const std::vector<std::pair<std::string, std::string>> cases = {
      {"plain text\n", "plain text\n"},
      {"## A heading\nthen", "[b:A heading]\nthen"},
      {"a **bold** and *it* and `co*de*`.", "a [b:bold] and [i:it] and [c:co*de*]."},
      {"***both***", "[bi:both]"},
      {"snake_case_name and 2 * 3 * 4", "snake_case_name and 2 * 3 * 4"},
      {"- one\n  * two\n", "• one\n  • two\n"},
      {"1. first\n", "1. first\n"},
      {"- [ ] task", "• [ ] task"},
      {"#hashtag", "#hashtag"},
      {"> quoted\n", "[d:│ quoted]\n"},
      {"---\n", "[d:────────\n]"},
      {"--flag\n", "--flag\n"},
      {"```cpp\nint *a = **b;\n\n# no\n```\nafter", "[c:int *a = **b;]\n[c:\n# no]\nafter"},
      {"see [the docs](https://x.dev/a) now", "see [u:the docs][d: (https://x.dev/a)] now"},
      {"see [a.cpp](src/a.cpp:3)", "see [u:a.cpp]"},
      {"array[0] = x[1]", "array[0] = x[1]"},
      {"an unfinished **bold", "an unfinished [b:bold]"},
      {"\\*not\\* it", "*not* it"},
      {"| a | b |\n|---|:-:|\n| **x1** | `y` |\nend", "[b:a] [d: │ ][b:b]\n[d:───┼──\n]x1[d: │ ]y\nend"},
      {"| just a pipe\n", "| just a pipe\n"},
      {"`one` line\n", "[c:one] line\n"},
      {"```not a fence``` here\n", "[c:not a fence] here\n"},
  };
  for (const auto& [source, want] : cases) {
    // However it's cut up, it has to look the same.
    for (const size_t step : {size_t(1), size_t(2), size_t(7), size_t(1000)}) {
      std::string got = drawn(source, step);
      SAME(got, want);
    }
  }
  SAME(drawn("| aaaaaaaa | b |\n|---|---|\n", 5, 8), "| aaaaaaaa | b |\n|---|---|\n");  // too wide to align
}

// ---- progress ----

void progress() {
  std::vector<Writing> seen;
  WritingProgress p([&](const Writing& w) { seen.push_back(w); });
  const std::string input = R"({"path": "src/ui/app.ts", "content": "one\ntwo \"q\" \\n\n{\n"})";
  p.feed(0, "write_file", false, input);
  CHECK(seen.size() == 1);
  SAME(seen.back().target, "src/ui/app.ts");
  CHECK(seen.back().lines == 3);  // an escaped backslash before an n isn't a line
  SAME(describe(seen.back()), "writing app.ts · 3 lines");
  p.feed(0, "write_file", false, "x");
  CHECK(seen.size() == 1);  // not on every event
  p.feed(1, "apply_patch", true, "*** Begin Patch\n*** Update File: lib/b.cpp\n+x\n");
  SAME(describe(seen.back()), "patching b.cpp · 3 lines");
  p.feed(2, "apply_patch", false, R"({"patch":"*** Begin Patch\n*** Add File: c.py\n+y)");
  SAME(describe(seen.back()), "patching c.py · 2 lines");
  SAME(describe({"read_file", "a", 0}), "");
  SAME(describe({"write_file", "", 0}), "writing a file");
}

std::vector<std::string> streamed(Api api, const std::vector<std::string>& events) {
  std::vector<std::string> out;
  StreamCallbacks cb;
  cb.reasoning_summaries = true;
  cb.on_delta = [&](std::string_view kind, std::string_view text) { out.push_back(std::string(kind) + ":" + std::string(text)); };
  cb.on_input = [&](size_t block, const std::string& tool, bool raw, std::string_view text) {
    out.push_back(std::to_string(block) + tool + (raw ? " raw:" : ":") + std::string(text));
  };
  StreamAccumulator acc(cb, api);
  for (const std::string& e : events) acc.handle("", e);
  CHECK(acc.error_type.empty());
  return out;
}

void stream_events() {
  CHECK((streamed(Api::AnthropicMessages,
                  {R"({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"t","name":"bash","input":{}}})",
                   R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"co"}})"}) ==
         std::vector<std::string>{"0bash:{\"co"}));
  CHECK((streamed(Api::OpenAIResponses,
                  {R"({"type":"response.output_item.added","output_index":0,"item":{"type":"reasoning","id":"r"}})",
                   R"({"type":"response.reasoning_summary_part.added","output_index":0,"item_id":"r","summary_index":0})",
                   R"({"type":"response.reasoning_summary_text.delta","output_index":0,"item_id":"r","summary_index":0,"delta":"Hm"})",
                   R"({"type":"response.reasoning_summary_part.added","output_index":0,"item_id":"r","summary_index":1})",
                   R"({"type":"response.output_item.added","output_index":1,"item":{"type":"custom_tool_call","id":"c","name":"apply_patch"}})",
                   R"({"type":"response.custom_tool_call_input.delta","output_index":1,"item_id":"c","delta":"*** B"})",
                   R"({"type":"response.output_item.added","output_index":2,"item":{"type":"function_call","id":"f","name":"bash"}})",
                   R"({"type":"response.function_call_arguments.delta","output_index":2,"item_id":"f","delta":"{"})"}) ==
         std::vector<std::string>{"thinking:Hm", "thinking:\n\n", "1apply_patch raw:*** B", "2bash:{"}));
  CHECK((streamed(Api::OpenAICompletions,
                  {R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"x","function":{"name":"bash","arguments":"{\"c"}}]}}]})"}) ==
         std::vector<std::string>{"0bash:{\"c"}));
  ResponsesRequest req{"gpt-6.2", "high", ""};
  CHECK(!responses_body(req, "", Value(json::Array{}))["reasoning"].find("summary"));
  req.summaries = true;
  SAME(responses_body(req, "", Value(json::Array{}))["reasoning"]["summary"].as_str(), "auto");
}

// ---- the end of a turn ----

void summaries() {
  TurnStats s;
  s.seconds = 12.34, s.requests = 3;
  s.usage.input = 1200, s.usage.cache_read = 40000, s.usage.output = 850;
  SAME(turn_summary(s), "12.3s · 3 requests · in 1.2k (cache read 40.0k, write 0, 97% cached) · out 850");
  SAME(short_turn_summary(s), "12.3s · 3 requests · 41.2k in (97% cached) · 850 out");
  s.cost = 0.0421, s.requests = 1, s.seconds = 185;
  SAME(short_turn_summary(s), "3m 05s · 1 request · 41.2k in (97% cached) · 850 out · $0.042");
  SAME(fmt_cost(0.0001), "<$0.001");
  SAME(fmt_cost(1.2), "$1.20");
}

void notifications() {
  std::map<std::string, std::string> vars;
  auto env = [&](const char* name) -> const char* {
    const auto it = vars.find(name);
    return it == vars.end() ? nullptr : it->second.c_str();
  };
  SAME(notification("done", env), "\a");
  vars = {{"TERM_PROGRAM", "ghostty"}};
  SAME(notification("done\x1b\\\a", env), "\x1b]9;done\\\x1b\\");  // nothing can end it early
  vars["TMUX"] = "x";
  SAME(notification("done", env), "\a");
  vars["PIKACHU_NOTIFY"] = "off";
  SAME(notification("done", env), "");
}

// ---- output while a command runs ----

void live_output() {
  Processes processes;
  std::mutex mu;
  std::string got;
  std::chrono::steady_clock::time_point first{};
  ToolContext ctx{"/tmp"};
  ctx.on_output = [&](std::string_view text) {
    std::lock_guard<std::mutex> g(mu);
    if (got.empty()) first = std::chrono::steady_clock::now();
    got += text;
  };
  const ToolResult r = processes.run(Value(Object{{"command", "echo one; sleep 0.6; echo two"}}), ctx);
  const auto end = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> g(mu);
  SAME(got, "one\ntwo\n");
  CHECK(end - first > std::chrono::milliseconds(400));  // it didn't wait for the end
  CHECK(r.text.find("one\ntwo") != std::string::npos);
}

// ---- connecting early ----

// Counts connections and requests. Answers each with nothing, and keeps the connection open.
class Server {
 public:
  Server() {
    fd_ = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof a;
    if (bind(fd_, reinterpret_cast<sockaddr*>(&a), n) || listen(fd_, 8) || getsockname(fd_, reinterpret_cast<sockaddr*>(&a), &n)) std::abort();
    port = ntohs(a.sin_port);
    std::thread([this] {
      for (int c; (c = accept(fd_, nullptr, nullptr)) >= 0;) {
        ++connections;
        std::thread([this, c] {
          std::string in;
          char buf[4096];
          for (ssize_t n; (n = read(c, buf, sizeof buf)) > 0;) {
            in.append(buf, static_cast<size_t>(n));
            if (const size_t end = in.find("\r\n\r\n"); end != std::string::npos && !silent) {
              {
                std::lock_guard<std::mutex> g(mu);
                requests.push_back(in.substr(0, end));
              }
              in.clear();
              const std::string reply = "HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n";
              if (write(c, reply.data(), reply.size()) < 0) break;
            }
          }
          close(c);
        }).detach();
      }
    }).detach();
  }
  std::string url(const std::string& path = "") const { return "http://127.0.0.1:" + std::to_string(port) + path; }
  int port = 0;
  std::atomic<int> connections{0};
  std::atomic<bool> silent{false};
  std::mutex mu;
  std::vector<std::string> requests;

 private:
  int fd_;
};

void early_connection() {
  Server& s = *new Server;  // its threads outlive this
  std::atomic<bool> cancel{false};
  HttpClient http;
  for (int i = 0; i < 20; ++i) http.connect_early(s.url("/v1"));
  std::string body;
  HttpResult r = http.fetch(s.url("/v1/models"), {"authorization: secret"}, nullptr, body, cancel, 5000);
  CHECK(r.status == 200);
  http.connect_early(s.url("/v1"));  // still fresh
  r = http.fetch(s.url("/v1/models"), {}, nullptr, body, cancel, 5000);
  {
    std::lock_guard<std::mutex> g(s.mu);
    CHECK(s.connections == 1);
    CHECK(s.requests.size() == 3);
    CHECK(s.requests[0].rfind("HEAD / HTTP", 0) == 0);
    CHECK(s.requests[0].find("secret") == std::string::npos);
  }

  // A server that doesn't answer the early request holds the real one up only briefly.
  Server& slow = *new Server;
  slow.silent = true;
  HttpClient other;
  other.connect_early(slow.url());
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const auto start = std::chrono::steady_clock::now();
  slow.silent = false;
  r = other.fetch(slow.url("/x"), {}, nullptr, body, cancel, 5000);
  CHECK(r.status == 200);
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(4));

  HttpClient nobody;  // one that fails is no trouble
  nobody.connect_early("http://127.0.0.1:1");
  nobody.connect_early("not a url");
}

// ---- saving in the background ----

void background_saves() {
  namespace fs = std::filesystem;
  char home[] = "/tmp/pikachu-live-XXXXXX";
  if (!mkdtemp(home)) std::abort();
  setenv("HOME", home, 1);
  const std::string project = std::string(home) + "/project";
  fs::create_directories(project);
  auto put = [&](const std::string& text) { std::ofstream(project + "/a.txt") << text; };
  put("before");
  Undo undo(project);
  UndoQueue queue(undo);
  std::string error;
  CHECK(!queue.wait());
  CHECK(undo.save({"", "", "first"}, error));
  put("after!");
  queue.start({"turn", "prompt", "bash x"});
  const auto r = queue.wait();
  CHECK(r && r->ok && r->changed == std::set<std::string>{"a.txt"});
  CHECK(!queue.wait());  // given once
  Undo::Result result;
  CHECK(undo.undo(result, error));
  std::ifstream in(project + "/a.txt");
  std::string text;
  in >> text;
  SAME(text, "before");
  std::error_code ec;
  fs::remove_all(home, ec);
}
}  // namespace

int main() {
  markdown();
  progress();
  stream_events();
  summaries();
  notifications();
  live_output();
  early_connection();
  background_saves();
  std::puts(failures ? "live: FAILED" : "live: all passed");
  return failures != 0;
}
