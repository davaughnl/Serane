// What the user sees and waits for while a turn runs: progress, streamed output, markdown, summaries,
// notifications, connecting early and saving in the background.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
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

struct Rendering {
  std::string source, want;
};

// Styled runs are written in brackets with a letter for each style: [b:bold].
std::string letters(const std::string& style) {
  static const std::pair<const char*, char> codes[] = {
      {ansi::bold, 'b'}, {ansi::italic, 'i'}, {ansi::cyan, 'c'}, {ansi::dim, 'd'}, {ansi::underline, 'u'}};
  std::string out;
  for (const auto& [code, letter] : codes)
    if (style.find(code) != std::string::npos) out += letter;
  return out;
}

// Feeds `source` to the renderer `step` bytes at a time, merging neighbouring runs of one style.
std::string drawn(const std::string& source, size_t step, int width = 0) {
  std::string out, open, held;
  auto flush = [&] {
    if (!held.empty()) out += open.empty() ? held : "[" + open + ":" + held + "]";
    held.clear();
  };
  TermMarkdown md([&](const std::string& style, std::string_view text) {
    if (const std::string name = letters(style); name != open) {
      flush();
      open = name;
    }
    held += text;
  }, width);
  for (std::string_view rest = source; !rest.empty(); rest.remove_prefix(std::min(step, rest.size())))
    md.feed(rest.substr(0, step));
  md.finish();
  flush();
  return out;
}

// However it's cut up, it has to look the same.
void renders(const std::vector<Rendering>& cases) {
  for (const Rendering& c : cases)
    for (const size_t step : {1, 2, 7, 1000}) SAME(drawn(c.source, step), c.want);
}

void markdown_inline() {
  renders({{"plain text\n", "plain text\n"},
           {"a **bold** and *it* and `co*de*`.", "a [b:bold] and [i:it] and [c:co*de*]."},
           {"***both***", "[bi:both]"},
           {"snake_case_name and 2 * 3 * 4", "snake_case_name and 2 * 3 * 4"},
           {"an unfinished **bold", "an unfinished [b:bold]"},
           {"\\*not\\* it", "*not* it"},
           {"`one` line\n", "[c:one] line\n"},
           {"```not a fence``` here\n", "[c:not a fence] here\n"}});
}

void markdown_links() {
  renders({{"see [the docs](https://x.dev/a) now", "see [u:the docs][d: (https://x.dev/a)] now"},
           {"see [a.cpp](src/a.cpp:3)", "see [u:a.cpp]"},
           {"array[0] = x[1]", "array[0] = x[1]"}});
}

void markdown_blocks() {
  renders({{"## A heading\nthen", "[b:A heading]\nthen"},
           {"#hashtag", "#hashtag"},
           {"- one\n  * two\n", "• one\n  • two\n"},
           {"1. first\n", "1. first\n"},
           {"- [ ] task", "• [ ] task"},
           {"> quoted\n", "[d:│ quoted]\n"},
           {"---\n", "[d:────────\n]"},
           {"--flag\n", "--flag\n"},
           {"```cpp\nint *a = **b;\n\n# no\n```\nafter", "[c:int *a = **b;]\n[c:\n# no]\nafter"}});
}

void markdown_tables() {
  renders({{"| a | b |\n|---|:-:|\n| **x1** | `y` |\nend", "[b:a] [d: │ ][b:b]\n[d:───┼──\n]x1[d: │ ]y\nend"},
           {"| just a pipe\n", "| just a pipe\n"}});
  SAME(drawn("| aaaaaaaa | b |\n|---|---|\n", 5, 8), "| aaaaaaaa | b |\n|---|---|\n");  // too wide to align
}

// ---- progress ----

void progress_while_writing() {
  std::vector<Writing> seen;
  WritingProgress p([&](const Writing& w) { seen.push_back(w); });
  auto latest = [&] { return describe(seen.back()); };

  p.feed(0, "write_file", false, R"({"path": "src/ui/app.ts", "content": "one\ntwo \"q\" \\n\n{\n"})");
  CHECK(seen.size() == 1);
  SAME(seen.back().target, "src/ui/app.ts");
  CHECK(seen.back().lines == 3);  // an escaped backslash before an n isn't a line
  SAME(latest(), "writing app.ts · 3 lines");
  p.feed(0, "write_file", false, "x");
  CHECK(seen.size() == 1);  // not on every event

  // Both ways of calling apply_patch: freeform, then as JSON that is still open.
  p.feed(1, "apply_patch", true, "*** Begin Patch\n*** Update File: lib/b.cpp\n+x\n");
  SAME(latest(), "patching b.cpp · 3 lines");
  p.feed(2, "apply_patch", false, R"({"patch":"*** Begin Patch\n*** Add File: c.py\n+y)");
  SAME(latest(), "patching c.py · 2 lines");
}

void progress_labels() {
  SAME(describe({"read_file", "a", 0}), "");
  SAME(describe({"write_file", "", 0}), "writing a file");
}

// ---- streamed deltas ----

struct Deltas {
  Api api;
  std::vector<std::string> events, want;
};

// What the callbacks hear: "kind:text" for text, "<block><tool>:input" for a tool's input.
std::vector<std::string> heard(const Deltas& stream) {
  std::vector<std::string> out;
  StreamCallbacks cb;
  cb.reasoning_summaries = true;
  cb.on_delta = [&](std::string_view kind, std::string_view text) { out.push_back(std::string(kind) + ":" + std::string(text)); };
  cb.on_input = [&](size_t block, const std::string& tool, bool raw, std::string_view text) {
    out.push_back(std::to_string(block) + tool + (raw ? " raw:" : ":") + std::string(text));
  };
  StreamAccumulator acc(cb, stream.api);
  for (const std::string& event : stream.events) acc.handle("", event);
  CHECK(acc.error_type.empty());
  return out;
}

void stream_events() {
  const Deltas streams[] = {
      {Api::AnthropicMessages,
       {R"({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"t","name":"bash","input":{}}})",
        R"({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"co"}})"},
       {"0bash:{\"co"}},
      {Api::OpenAIResponses,
       {R"({"type":"response.output_item.added","output_index":0,"item":{"type":"reasoning","id":"r"}})",
        R"({"type":"response.reasoning_summary_part.added","output_index":0,"item_id":"r","summary_index":0})",
        R"({"type":"response.reasoning_summary_text.delta","output_index":0,"item_id":"r","summary_index":0,"delta":"Hm"})",
        R"({"type":"response.reasoning_summary_part.added","output_index":0,"item_id":"r","summary_index":1})",
        R"({"type":"response.output_item.added","output_index":1,"item":{"type":"custom_tool_call","id":"c","name":"apply_patch"}})",
        R"({"type":"response.custom_tool_call_input.delta","output_index":1,"item_id":"c","delta":"*** B"})",
        R"({"type":"response.output_item.added","output_index":2,"item":{"type":"function_call","id":"f","name":"bash"}})",
        R"({"type":"response.function_call_arguments.delta","output_index":2,"item_id":"f","delta":"{"})"},
       {"thinking:Hm", "thinking:\n\n", "1apply_patch raw:*** B", "2bash:{"}},
      {Api::OpenAICompletions,
       {R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"x","function":{"name":"bash","arguments":"{\"c"}}]}}]})"},
       {"0bash:{\"c"}},
  };
  for (const Deltas& stream : streams) CHECK(heard(stream) == stream.want);
}

void summaries_are_only_asked_for() {
  ResponsesRequest req{"gpt-6.2", "high", ""};
  auto reasoning = [&] { return responses_body(req, "", Value(json::Array{}))["reasoning"]; };
  CHECK(!reasoning().find("summary"));
  req.summaries = true;
  SAME(reasoning()["summary"].as_str(), "auto");
}

// ---- the end of a turn ----

void turn_summaries() {
  TurnStats s;
  s.seconds = 12.34, s.requests = 3;
  s.usage.input = 1200, s.usage.cache_read = 40000, s.usage.output = 850;
  SAME(turn_summary(s), "12.3s · 3 requests · in 1.2k (cache read 40.0k, write 0, 97% cached) · out 850");
  SAME(short_turn_summary(s), "12.3s · 3 requests · 41.2k in (97% cached) · 850 out");
  s.cost = 0.0421, s.requests = 1, s.seconds = 185;
  SAME(short_turn_summary(s), "3m 05s · 1 request · 41.2k in (97% cached) · 850 out · $0.042");
}

void costs() {
  SAME(fmt_cost(0.0001), "<$0.001");
  SAME(fmt_cost(1.2), "$1.20");
}

void notifications() {
  using Environment = std::map<std::string, std::string>;
  auto sent = [](const Environment& vars, const std::string& message = "done") {
    return notification(message, [&](const char* name) -> const char* {
      const auto it = vars.find(name);
      return it == vars.end() ? nullptr : it->second.c_str();
    });
  };
  SAME(sent({}), "\a");
  SAME(sent({{"TERM_PROGRAM", "ghostty"}}, "done\x1b\\\a"), "\x1b]9;done\\\x1b\\");  // nothing can end it early
  SAME(sent({{"TERM_PROGRAM", "ghostty"}, {"TMUX", "x"}}), "\a");
  SAME(sent({{"TERM_PROGRAM", "ghostty"}, {"TMUX", "x"}, {"SERANE_NOTIFY", "off"}}), "");
}

// ---- output while a command runs ----

void live_output() {
  using Clock = std::chrono::steady_clock;
  std::mutex mu;
  std::string got;
  Clock::time_point first{};
  ToolContext ctx{"/tmp"};
  ctx.on_output = [&](std::string_view text) {
    const std::lock_guard lock(mu);
    if (got.empty()) first = Clock::now();
    got += text;
  };
  Processes processes;
  const ToolResult result = processes.run(Value(Object{{"command", "echo one; sleep 0.6; echo two"}}), ctx);
  const auto end = Clock::now();
  const std::lock_guard lock(mu);
  SAME(got, "one\ntwo\n");
  CHECK(end - first > std::chrono::milliseconds(400));  // it didn't wait for the end
  CHECK(result.text.find("one\ntwo") != std::string::npos);
}

// ---- connecting early ----

// A loopback server that counts connections, records each request's head, answers with nothing and keeps the
// connection open. While `silent`, it reads without answering. Never destroyed: its threads run on.
class Server {
 public:
  std::atomic<int> connections{0};
  std::atomic<bool> silent{false};

  static Server& start() { return *new Server; }

  std::string url(const std::string& path = "") const { return "http://127.0.0.1:" + std::to_string(port_) + path; }

  std::vector<std::string> requests() {
    const std::lock_guard lock(mu_);
    return requests_;
  }

 private:
  Server() : fd_(socket(AF_INET, SOCK_STREAM, 0)) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof address;
    auto* generic = reinterpret_cast<sockaddr*>(&address);
    if (bind(fd_, generic, size) || listen(fd_, 8) || getsockname(fd_, generic, &size)) std::abort();
    port_ = ntohs(address.sin_port);
    std::thread(&Server::accept_all, this).detach();
  }

  void accept_all() {
    for (int client; (client = accept(fd_, nullptr, nullptr)) >= 0;) {
      ++connections;
      std::thread(&Server::serve, this, client).detach();
    }
  }

  void serve(int client) {
    static const std::string reply = "HTTP/1.1 200 OK\r\ncontent-length: 0\r\n\r\n";
    std::string pending;
    char buffer[4096];
    for (ssize_t n; (n = read(client, buffer, sizeof buffer)) > 0;) {
      pending.append(buffer, static_cast<size_t>(n));
      const size_t end = pending.find("\r\n\r\n");
      if (end == std::string::npos || silent) continue;
      {
        const std::lock_guard lock(mu_);
        requests_.push_back(pending.substr(0, end));
      }
      pending.clear();
      if (write(client, reply.data(), reply.size()) < 0) break;
    }
    close(client);
  }

  int fd_, port_ = 0;
  std::mutex mu_;
  std::vector<std::string> requests_;
};

HttpResult get(HttpClient& http, const std::string& url, const std::vector<std::string>& headers = {}) {
  std::atomic<bool> cancel{false};
  std::string body;
  return http.fetch(url, headers, nullptr, body, cancel, 5000);
}

void early_connection_is_reused() {
  Server& server = Server::start();
  HttpClient http;
  for (int i = 0; i < 20; ++i) http.connect_early(server.url("/v1"));
  const HttpResult first = get(http, server.url("/v1/models"), {"authorization: secret"});
  CHECK(first.status == 200);
  http.connect_early(server.url("/v1"));  // still fresh
  get(http, server.url("/v1/models"));

  const std::vector<std::string> requests = server.requests();
  CHECK(server.connections == 1);
  CHECK(requests.size() == 3);
  CHECK(requests[0].rfind("HEAD / HTTP", 0) == 0);
  CHECK(requests[0].find("secret") == std::string::npos);
}

// A server that doesn't answer the early request holds the real one up only briefly.
void silent_early_request() {
  Server& slow = Server::start();
  slow.silent = true;
  HttpClient http;
  http.connect_early(slow.url());
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const auto start = std::chrono::steady_clock::now();
  slow.silent = false;
  CHECK(get(http, slow.url("/x")).status == 200);
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(4));
}

void failed_early_connection() {
  HttpClient http;  // one that fails is no trouble
  http.connect_early("http://127.0.0.1:1");
  http.connect_early("not a url");
}

// ---- saving in the background ----

// A project folder inside a throwaway HOME, so undo keeps its history there.
struct Project {
  std::string home, dir;
  Project() {
    char name[] = "/tmp/serane-live-XXXXXX";
    if (!mkdtemp(name)) std::abort();
    home = name;
    dir = home + "/project";
    setenv("HOME", home.c_str(), 1);
    std::filesystem::create_directories(dir);
  }
  ~Project() {
    std::error_code ignored;
    std::filesystem::remove_all(home, ignored);
  }
  void write(const std::string& text) const { std::ofstream(dir + "/a.txt") << text; }
  std::string first_word() const {
    std::string word;
    std::ifstream(dir + "/a.txt") >> word;
    return word;
  }
};

void background_saves() {
  const Project project;
  project.write("before");
  Undo undo(project.dir);
  UndoQueue queue(undo);
  std::string error;
  CHECK(!queue.wait());
  CHECK(undo.save({"", "", "first"}, error));

  project.write("after!");
  queue.start({"turn", "prompt", "bash x"});
  const auto saved = queue.wait();
  CHECK(saved && saved->ok && saved->changed == std::set<std::string>{"a.txt"});
  CHECK(!queue.wait());  // given once

  Undo::Result undone;
  CHECK(undo.undo(undone, error));
  SAME(project.first_word(), "before");
}
}  // namespace

int main() {
  for (void (*test)() : {markdown_inline, markdown_links, markdown_blocks, markdown_tables, progress_while_writing,
                         progress_labels, stream_events, summaries_are_only_asked_for, turn_summaries, costs, notifications,
                         live_output, early_connection_is_reused, silent_early_request, failed_early_connection,
                         background_saves})
    test();
  std::puts(failures ? "live: FAILED" : "live: all passed");
  return failures != 0;
}
