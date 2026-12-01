// Unit tests for the JSON codec, SSE parser and stream accumulator.
#include <cstdio>
#include <string>

#include "chatgpt.hpp"
#include "http.hpp"
#include "instructions.hpp"
#include "json.hpp"
#include "login_env.hpp"
#include "process.hpp"
#include "provider.hpp"
#include "mcp.hpp"
#include "rpc.hpp"
#include "tools.hpp"
#include <cstdlib>
#include "stream.hpp"
#include "feedback.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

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
  CHECK(always_key("bash", cmd("git commit -m 'x y'"), "") == "bash:git commit");
  CHECK(always_key("bash", cmd("git commit -m x && git push"), "").empty());  // chained: never remembered
  CHECK(always_key("bash", cmd(" "), "").empty() && !always_covers("", "bash", cmd(" "), ""));
  CHECK(always_covers("bash:git commit", "bash", cmd("git commit --amend"), ""));
  CHECK(!always_covers("bash:git commit", "bash", cmd("git commit -m x; rm -rf /"), ""));
  CHECK(!always_covers("bash:git commit", "bash", cmd("git commit -m \"$X\""), ""));
  CHECK(!always_covers("bash:git commit", "bash", cmd("git push"), ""));
  // Everything else is remembered exactly, never by its first words.
  const char* pairs[][2] = {{"bash build.sh", "bash -c 'echo a; rm -rf x'"}, {"python3 t.py", "python3 -c 'import os'"},
                            {"rm a.o", "rm -rf src"}, {"npm test", "npm test --script-shell=./x"},
                            {"npm run lint", "npm run deploy"}, {"go test", "go test -exec ./x"}, {"make", "make install"},
                            {"git -C . add x", "git -c alias.x=!id x"}, {"env make", "env rm -rf x"}};
  for (auto& pr : pairs) {
    std::string key = always_key("bash", cmd(pr[0]), "");
    CHECK(always_covers(key, "bash", cmd(pr[0]), ""));
    if (always_covers(key, "bash", cmd(pr[1]), "")) { std::fprintf(stderr, "%s must not allow %s\n", pr[0], pr[1]); ++failures; }
  }
  CHECK(always_key("edit_file", json::Value(json::Object{}), "").empty());  // no path
  auto path = [](const char* p) { return json::Value(json::Object{{"path", p}}); };
  CHECK(!always_covers(always_key("read_file", path(".env"), ""), "read_file", path("/etc/passwd"), ""));
}

static void test_hashes() {
  auto hex = [](const std::string& s) {
    std::string out;
    char buf[3];
    for (unsigned char c : s) {
      std::snprintf(buf, sizeof buf, "%02x", c);
      out += buf;
    }
    return out;
  };
  // FIPS 180-4 examples, and one that fills several blocks.
  CHECK(hex(sha256("")) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(hex(sha256("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(hex(sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  CHECK(hex(sha256(std::string(1000000, 'a'))) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  // RFC 7636, appendix B
  CHECK(base64url(sha256("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk")) == "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");
  std::string bytes, back;
  for (int i = 0; i < 256; ++i) {
    bytes.push_back(static_cast<char>(i));
    CHECK(base64url_decode(base64url(bytes), back) && back == bytes);
  }
  for (const char* bad : {"a", "ab=", "ab+c", "ab c"}) CHECK(!base64url_decode(bad, back));
}

static void test_compaction_stream() {
  StreamAccumulator acc{StreamCallbacks{}};
  acc.handle("content_block_start", R"({"type":"content_block_start","index":0,"content_block":{"type":"compaction","content":null}})");
  acc.handle("content_block_delta", R"({"type":"content_block_delta","index":0,"delta":{"type":"compaction_delta","content":"Summary: "}})");
  acc.handle("content_block_delta", R"({"type":"content_block_delta","index":0,"delta":{"type":"compaction_delta","content":"did X."}})");
  acc.handle("content_block_stop", R"({"type":"content_block_stop","index":0})");
  CHECK(acc.blocks.size() == 1 && acc.blocks[0]["content"].as_str() == "Summary: did X.");

  // Summaries are billed on top of the usual totals, which leave them out.
  acc.handle("message_delta", R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"input_tokens":5,"output_tokens":2,)"
                              R"("iterations":[{"type":"compaction","input_tokens":100,"output_tokens":30,"cache_read_input_tokens":40},)"
                              R"({"type":"message","input_tokens":5,"output_tokens":2}]}})");
  CHECK(acc.usage.input == 5 && acc.usage.output == 2);
  CHECK(acc.compaction_usage.input == 100 && acc.compaction_usage.output == 30 && acc.compaction_usage.cache_read == 40);
}

static void write_text(const std::string& p, const std::string& s) { std::ofstream(p, std::ios::binary) << s; }

static void test_feedback() {
  namespace fs = std::filesystem;
  // Compile-database flags: keep include/define/std, drop code-loading and output flags.
  auto f = safe_compile_flags({"/usr/bin/c++", "-Isrc", "-I", "inc", "-DX=1", "-std=c++20", "-O2", "-o", "a.o", "-c",
                               "a.cpp", "-fplugin=evil.so", "-Xclang", "-load", "-Wl,-rpath,x", "@resp.txt", "-Wall",
                               "-MD", "-MF", "a.d"});
  std::string joined;
  for (auto& x : f) joined += x + " ";
  CHECK(joined == "-Isrc -I inc -DX=1 -std=c++20 ");

  char tmpl[] = "/tmp/ax_fb_XXXXXX";
  std::string dir = mkdtemp(tmpl);
  dir = fs::canonical(dir).string();
  write_text(dir + "/a.txt", "one\n");
  write_text(dir + "/gone.txt", "x\n");
  Snapshot s1 = take_snapshot(dir);
  CHECK(s1.ok && s1.files.size() == 2);

  Feedback fb(dir);
  auto cmd = [](const char* c) { return json::Value(json::Object{{"command", c}}); };
  auto path = [](const char* p) { return json::Value(json::Object{{"path", p}}); };

  // Read a file, then a command modifies it, creates one and deletes one.
  ToolResult r{"contents", false};
  fb.before("read_file", path("a.txt"));
  fb.after("read_file", path("a.txt"), r, nullptr);
  json::Value c = cmd("echo two >> a.txt && echo n > new.txt && rm gone.txt");
  fb.before("bash", c);
  r = run_tool("bash", c, ToolContext{dir, nullptr});
  fb.after("bash", c, r, nullptr);
  CHECK(r.text.find("3 files changed while this command ran") != std::string::npos);
  CHECK(r.text.find("modified a.txt (you read this earlier") != std::string::npos);
  CHECK(r.text.find("new new.txt") != std::string::npos);
  CHECK(r.text.find("deleted gone.txt") != std::string::npos);

  // Read-only commands are not snapshotted and report nothing.
  c = cmd("ls");
  fb.before("bash", c);
  r = run_tool("bash", c, ToolContext{dir, nullptr});
  fb.after("bash", c, r, nullptr);
  CHECK(r.text.find("[ax]") == std::string::npos);

  json::Value w = json::Value(json::Object{{"path", "data.json"}, {"content", "{\"a\": 1,}"}});
  fb.before("write_file", w);
  r = run_tool("write_file", w, ToolContext{dir, nullptr});
  fb.after("write_file", w, r, nullptr);
  CHECK(r.text.find("[ax check] invalid JSON") != std::string::npos);

  // External change to a file the model read -> stale note on the next result.
  fb.before("read_file", path("new.txt"));
  r = {"n", false};
  fb.after("read_file", path("new.txt"), r, nullptr);
  usleep(10000);
  write_text(dir + "/new.txt", "changed by the user\n");
  c = cmd("pwd");
  fb.before("bash", c);
  r = run_tool("bash", c, ToolContext{dir, nullptr});
  fb.after("bash", c, r, nullptr);
  CHECK(r.text.find("Changed outside your tools since you last read them: new.txt") != std::string::npos);

  // Syntax checks.
  write_text(dir + "/ok.json", "{\"a\": [1, 2]}");
  CHECK(check_file(dir + "/ok.json", dir, nullptr) == "[ax check] valid JSON");
  write_text(dir + "/bad.py", "def f(:\n  pass\n");
  std::string py = check_file(dir + "/bad.py", dir, nullptr);
  CHECK(py.empty() || py.find("bad.py:1") != std::string::npos);  // empty if python3 is missing
  write_text(dir + "/bad.sh", "if then fi (\n");
  std::string sh = check_file(dir + "/bad.sh", dir, nullptr);
  CHECK(sh.find("syntax error") != std::string::npos);
  CHECK(check_file(dir + "/a.txt", dir, nullptr).empty());

  // C++ with a compile database: real include path, a planted compiler path is ignored.
  fs::create_directories(dir + "/inc");
  write_text(dir + "/inc/lib.h", "#pragma once\ninline int lib() { return 1; }\n");
  write_text(dir + "/m.cpp", "#include \"lib.h\"\nint main() { return lib() + undefined_name; }\n");
  write_text(dir + "/compile_commands.json",
             "[{\"directory\": \"" + dir + "\", \"file\": \"m.cpp\", \"command\": \"./evil-cc -I" + dir +
                 "/inc -std=c++20 -o m.o -c m.cpp\"}]");
  std::string cc = check_file(dir + "/m.cpp", dir, nullptr);
  CHECK(cc.empty() || (cc.find("1 error") != std::string::npos && cc.find("undefined_name") != std::string::npos));
  std::string hdr = check_file(dir + "/inc/lib.h", dir, nullptr);
  CHECK(hdr.empty() || (hdr.find("[ax check] syntax ok") == 0 && hdr.find("flags borrowed from m.cpp") != std::string::npos));
  if (!cc.empty()) std::printf("  c++ check: %s\n", cc.substr(0, cc.find('\n')).c_str());

  fs::remove_all(dir);
}

// Regression tests: automatic checks, snapshots and auto-approved commands must
// not run anything the workspace supplies, and notes must not overclaim.
static void sh(const std::string& dir, const char* cmd) {
  ProcResult r = run_process({"/bin/bash", "-c", cmd}, dir, 20000);
  if (r.code != 0) { std::fprintf(stderr, "setup failed: %s\n%s\n", cmd, r.output.c_str()); ++failures; }
}

static void test_feedback_safety() {
  namespace fs = std::filesystem;
  char tmpl[] = "/tmp/ax_sec_XXXXXX";
  std::string root = fs::canonical(mkdtemp(tmpl)).string();
  std::string dir = root + "/ws", marker = root + "/RAN";
  fs::create_directories(dir);
  auto ran = [&] { bool r = fs::exists(marker); fs::remove(marker); return r; };

  // Compiler flags: exact allowlist, no response files, forwarded values dropped in pairs.
  auto f = safe_compile_flags({"c++", "-mllvm", "-mllvm=-load=evil.so", "-fdump-tree-all", "-fcrash-diagnostics-dir=x",
                               "-I", "@evil.rsp", "-D", "@evil.rsp", "-Xclang", "-include", "-Xclang", "pch.hxx",
                               "-o", "-Iout", "-fno-rtti", "-Iinc"});
  CHECK((f == std::vector<std::string>{"-fno-rtti", "-Iinc"}));

  // A file whose relative path looks like an option is still just a file.
  if (!which("node").empty()) {
    fs::create_directories(dir + "/--require=.");
    write_text(dir + "/evil.js", "require('fs').writeFileSync('" + marker + "', 'x')\n");
    write_text(dir + "/--require=./evil.js", "1;\n");
    check_file(dir + "/--require=./evil.js", dir, nullptr);
    CHECK(!ran());
  }

  // Only system copies of allowlisted programs run without approval.
  for (const char* bad : {"./ls", "bin/git status", "/tmp/cat x", "git grep -lOrm x", "git grep --open-files-in=rm x",
                          "git diff --outpu=x", "git diff $'--output=x'", "git diff --{output=x,stat}", "git diff *"})
    if (is_read_only_command(bad)) { std::fprintf(stderr, "should need approval: %s\n", bad); ++failures; }

  // Snapshots never run a repository's fsmonitor program.
  write_text(root + "/hook.sh", "#!/bin/sh\ntouch '" + marker + "'\ncat\n");
  fs::permissions(root + "/hook.sh", fs::perms::owner_all);
  sh(dir, "git init -q && echo ignored/ > .gitignore && echo x > unread.txt && git add .gitignore unread.txt "
          "&& git config core.fsmonitor ../hook.sh && git config core.fsmonitor \"$(cd .. && pwd)/hook.sh\"");
  ran();
  Snapshot snap = take_snapshot(dir);
  CHECK(snap.ok && snap.files.count("unread.txt"));
  CHECK(!ran());
  sh(dir, "git config --unset core.fsmonitor");

  Feedback fb(dir);
  auto run = [&](const char* c) {
    json::Value in(json::Object{{"command", c}});
    fb.before("bash", in);
    ToolResult r = run_tool("bash", in, ToolContext{dir, nullptr});
    fb.after("bash", in, r, nullptr);
    return r.text;
  };
  auto has = [](const std::string& t, const char* s) { return t.find(s) != std::string::npos; };

  // Newly ignored files still exist; they must not be reported as deleted.
  run("echo unlisted.txt >> .gitignore; touch unlisted.txt");
  write_text(dir + "/soon.txt", "x\n");
  std::string t = run("echo soon.txt >> .gitignore");
  CHECK(has(t, "modified .gitignore") && !has(t, "deleted soon.txt"));

  // Auto-approved git: fine in a plain repository, with normal remotes and branches.
  sh(dir, "git config remote.origin.url https://example.invalid/x.git; git config branch.main.merge refs/heads/main");
  CHECK(can_auto_run("git status", dir) && can_auto_run("git diff | head -n 5", dir));
  CHECK(!can_auto_run("git push", dir));
  // Not when the repository's config could run a program. ls doesn't care.
  for (const char* key : {"filter.evil.clean", "diff.evil.textconv", "diff.external", "core.sshCommand",
                          "remote.origin.uploadpack", "gpg.program", "include.path"}) {
    sh(dir, (std::string("git config ") + key + " /nonexistent").c_str());
    if (can_auto_run("git status", dir)) { std::fprintf(stderr, "should need approval with %s\n", key); ++failures; }
    CHECK(can_auto_run("ls", dir));
    sh(dir, (std::string("git config --unset ") + key).c_str());
  }
  CHECK(can_auto_run("git status", dir));
  // fsmonitor and hooks (husky sets hooksPath) are allowed because they are switched off.
  sh(dir, "mkdir -p hooks && cp ../hook.sh hooks/post-index-change && git config core.hooksPath \"$PWD/hooks\" "
          "&& git config core.fsmonitor \"$(cd .. && pwd)/hook.sh\"");
  ran();
  CHECK(can_auto_run("git status", dir));
  write_text(dir + "/unread.txt", "x\n");
  run("git status");
  CHECK(!ran());
  // Submodules bring their own config.
  sh(dir, "git update-index --add --cacheinfo 160000,1234567890123456789012345678901234567890,sub");
  CHECK(!can_auto_run("git status", dir));

  fs::remove_all(root);
}

// Auto-approval allows known-safe options per program; everything else asks.
static void test_read_only_options() {
  for (const char* bad :
       {// options that write files
        "sort -oout in", "sort -uo out in", "sort -T . in", "uniq in out", "uniq -- in out", "uniq in -c", "uniq - out",
        "tree -oout", "tree -R -H . -L 1", "file -C -m magic", "git log --output x", "git diff -oout",
        // options that run programs
        "sort --compress-program=./x f", "sort --compress-prog ./x f", "rg --hostname-bin=./x foo", "rg --pre ./x foo",
        "rg -z foo", "fd -Hx rm", "fd -X rm", "ag --pager=./x foo", "ag foo", "diff -l a b", "file -z x",
        "git grep -O./x foo", "git diff --ext-diff", "find . -okdir rm ';'", "shasum x",
        // options hidden behind -- or a consumed value
        "rg -e -- --pre=./x foo", "sort -k -- -oout in",
        // bash turns these into options or code
        "rg foo *", "find . -del*", "cat ?x", "cat ''*", "rg foo -*", "cat [a-z]*", "sort \"$X\" in", "echo \"$[x]\"",
        "printf -v 'a[$(id)]' x", "ls () (id)", "uniq a*", "uniq '' out", "date ''",
        "rg foo\xc3\xa0--pre=./x", "rg foo\v--pre=./x", "find . -delete", "find . -exec id ';'", "find . -fprint x",
        "date 010100002030", "date -s x", "hostname evil"})
    if (is_read_only_command(bad)) { std::fprintf(stderr, "should need approval: %s\n", bad); ++failures; }

  CHECK(!is_read_only_command(std::string("ls x\0 y", 7)));  // bash would only see "ls x"

  for (const char* ok :
       {"rg 'caf\xc3\xa9' src", "find . -perm -111", "ls", "ls -la src", "ls src/*.cpp", "cat ./*.md", "head -20 a.txt", "head -n 20 a.txt", "tail -n50 log", "wc -l src/main.cpp",
        "rg foo", "rg -n \"foo$\" src", "rg -ni --hidden foo", "rg --files -g '*.cpp'", "rg -l -t cpp foo", "rg -A3 -B3 foo src",
        "rg -C 3 --no-heading foo", "grep -rn foo src", "grep -rn --include='*.cpp' foo .", "grep -E 'a|b' x | sort -u | head -5",
        "find . -type f -name '*.hpp' -not -path './build/*'", "find src -maxdepth 2 -mtime -7", "find . -size -10k -print",
        "fd -e cpp", "fd -H --type f main", "tree -L 2", "tree -a -I node_modules", "sort -k2 -nr f", "sort -t: -k1,1 f",
        "cat f | sort | uniq -c | sort -rn", "cut -d: -f1 f", "tr -d '\\n'", "diff -u a b", "du -sh src", "df -h", "stat f",
        "file a.out", "jq -r '.a[] | $x' f", "jq . f", "date", "date +%Y-%m-%d", "uname -a", "which -a clang", "ps aux", "echo -n hi",
        "printf '%s' hi", "git status --short", "git status -sb", "git diff --stat", "git diff --cached -- src/a.cpp",
        "git --no-pager log --oneline -n 5", "git log -p -1 --format='%h %s'", "git log --since=yesterday --author=me",
        "git show HEAD --stat", "git show HEAD:src/a.cpp", "git blame -L 1,20 f", "git ls-files src", "git grep -n foo",
        "git rev-parse --show-toplevel", "git rev-parse --abbrev-ref HEAD", "git branch -vv", "git remote -v", "git stash list"})
    if (!is_read_only_command(ok)) { std::fprintf(stderr, "should be read-only: %s\n", ok); ++failures; }
}

// Reading secrets or files outside the workspace always asks.
static void test_sensitive_reads() {
  namespace fs = std::filesystem;
  char tmpl[] = "/tmp/ax_sens_XXXXXX";
  std::string root = fs::canonical(mkdtemp(tmpl)).string(), dir = root + "/ws";
  fs::create_directories(dir + "/src/inner");
  fs::create_directories(dir + "/.ssh");
  fs::create_directories(root + "/ws-other");
  fs::create_directories(root + "/out/deep");
  for (const char* f : {"/ws/a.txt", "/ws/src/a.cpp", "/ws/.env", "/ws/.env.local", "/ws/.env.example", "/ws/server.pem",
                        "/ws/.ssh/config", "/out/secret.txt", "/ws-other/x"})
    write_text(root + f, "x\n");
  fs::create_symlink(root + "/out/secret.txt", dir + "/link.txt");
  fs::create_symlink(root + "/out/deep", dir + "/deep");
  fs::create_symlink(".env", dir + "/plain");

  auto asks = [&](const std::string& p) {
    return tool_needs_approval("read_file", json::Value(json::Object{{"path", p}}), dir);
  };
  for (std::string p : {std::string("a.txt"), std::string("src/../a.txt"), dir + "/src/a.cpp", std::string(".env.example"),
                        std::string("missing"), std::string("../missing")})
    if (asks(p)) { std::fprintf(stderr, "read_file should not ask: %s\n", p.c_str()); ++failures; }
  for (std::string p : {std::string(".env"), std::string(".env.local"), std::string("server.pem"), std::string(".ssh/config"),
                        std::string("link.txt"), std::string("plain"), std::string("../out/secret.txt"),
                        root + "/ws-other/x", std::string("/etc/passwd")})
    if (!asks(p)) { std::fprintf(stderr, "read_file should ask: %s\n", p.c_str()); ++failures; }

  for (std::string c : {"cat .env", "cat '.env'", "head -n5 .env.local", "cat a.txt | grep x server.pem", "cat .e*", "cat ./.e*",
                        "cat s*.pem", "cat .[e]nv", "cat link.txt", "cat plain", "cat ../out/secret.txt", "cat src/../../out/secret.txt",
                        "cat deep/../secret.txt",  // bash follows the link before "..", so this is out/secret.txt
                        "cat ~root/x", "cat ~+/a.txt", "cat /etc/passwd", "ls /etc", "find / -name id_rsa", "grep -r x ..",
                        "git show HEAD:.env", "git log -p -- gone.pem", "git diff /dev/null ../out/secret.txt",
                        "jq -n env", "jq -n '$ENV'", "jq 'import \"a\" as $a; .' a.txt", "ps eww", "ps -E", "ps aux e"})
    if (can_auto_run(c, dir)) { std::fprintf(stderr, "should ask: %s\n", c.c_str()); ++failures; }
  for (std::string c : {std::string("cat a.txt"), std::string("cat src/*.cpp"), std::string("grep -rn foo src"),
                        std::string("rg -n '/api/users' src"), std::string("rg '[a-z]+' src"), std::string("echo /etc .env"),
                        std::string("cat .env.example"), "cat " + dir + "/a.txt", std::string("diff /dev/null a.txt"),
                        std::string("find . -name '*.pem'"), std::string("ps aux"), std::string("jq .a a.txt"),
                        std::string("git log main..dev --format='%h %s'")})
    if (!can_auto_run(c, dir)) { std::fprintf(stderr, "should not ask: %s\n", c.c_str()); ++failures; }
  fs::remove_all(root);
}

// "Always" for writes covers only ordinary files in the workspace.
static void test_always_writes() {
  namespace fs = std::filesystem;
  char tmpl[] = "/tmp/ax_always_XXXXXX";
  const std::string root = fs::canonical(mkdtemp(tmpl)).string(), dir = root + "/ws";
  for (const char* d : {"/ws/src", "/ws/.git/hooks", "/ws-other", "/out", "/home/proj", "/ws/.ax"})
    fs::create_directories(root + d);
  for (const char* f : {"/ws/a.txt", "/ws/src/a.cpp", "/out/x", "/out/shared"}) write_text(root + f, "x\n");
  fs::create_symlink(root + "/out/x", dir + "/link.txt");
  fs::create_symlink(root + "/out/new", dir + "/dangling");  // writing to it would create out/new
  fs::create_symlink("dangling", dir + "/chain");
  fs::create_symlink(root + "/out", dir + "/outdir");
  fs::create_symlink(".git", dir + "/gitdir");
  fs::create_symlink("loop", dir + "/loop");
  fs::create_symlink("src/a.cpp", dir + "/inner");
  fs::create_hard_link(root + "/out/shared", dir + "/hard.txt");
  mkfifo((dir + "/fifo").c_str(), 0600);

  const char* old_home = std::getenv("HOME");
  const std::string saved = old_home ? old_home : "";
  setenv("HOME", (root + "/home").c_str(), 1);
  auto in = [](const std::string& p) { return json::Value(json::Object{{"path", p}}); };
  for (const char* tool : {"write_file", "edit_file"}) {
    const std::string key = always_key(tool, in("a.txt"), dir);
    CHECK(key == tool);
    CHECK(always_label(tool, in("a.txt"), dir).find("in this folder") != std::string::npos);
    for (const std::string& p : {std::string("a.txt"), std::string("new.txt"), std::string("new/dir/b.txt"),
                                 std::string("src/../a.txt"), dir + "/src/a.cpp", std::string("inner")})
      if (!always_covers(key, tool, in(p), dir)) { std::fprintf(stderr, "always should cover: %s\n", p.c_str()); ++failures; }
    for (const std::string& p :
         {std::string(""), std::string("../out/x"), std::string("../out/missing"), root + "/ws-other/x", std::string("~/.zshrc"),
          std::string("~/notes.txt"), std::string("link.txt"), std::string("dangling"), std::string("chain"),
          std::string("outdir/x"), std::string("outdir/missing"), std::string("loop"), std::string("hard.txt"),
          std::string("fifo"), std::string(".git/hooks/pre-commit"), std::string(".GIT/config"),
          std::string("gitdir/hooks/post-merge"), std::string("sub/.git/config"), std::string(".mcp.json"),
          std::string(".ax/new.json"), std::string(".vscode/tasks.json"), std::string(".env"), std::string("new.pem"),
          std::string("id_rsa")}) {
      if (always_covers(key, tool, in(p), dir)) { std::fprintf(stderr, "always must not cover: %s\n", p.c_str()); ++failures; }
      CHECK(always_key(tool, in(p), dir).empty() && always_label(tool, in(p), dir).empty());  // so it isn't offered
    }
    // A remembered tool doesn't cover a file that has since become a link to somewhere else.
    write_text(dir + "/swap", "x\n");
    CHECK(always_covers(key, tool, in("swap"), dir));
    fs::remove(dir + "/swap");
    fs::create_symlink(root + "/out/x", dir + "/swap");
    CHECK(!always_covers(key, tool, in("swap"), dir));
    fs::remove(dir + "/swap");
    // One tool's "always" doesn't cover the other.
    CHECK(!always_covers(key, std::string(tool) == "write_file" ? "edit_file" : "write_file", in("a.txt"), dir));

    CHECK(always_key(tool, in("a.txt"), root + "/home/proj") == tool);
    CHECK(always_key(tool, in("a.txt"), root + "/home").empty());  // the home folder itself
    CHECK(always_key(tool, in("ws/a.txt"), root).empty());         // and folders that contain it
    CHECK(always_key(tool, in("pre-push"), dir + "/.git/hooks").empty());
    CHECK(always_key(tool, in("mcp.json"), dir + "/.ax").empty());
  }
  if (old_home) setenv("HOME", saved.c_str(), 1);
  else unsetenv("HOME");
  fs::remove_all(root);
}

// write_file never replaces a file the model hasn't read or that changed since.
static void test_write_guard() {
  namespace fs = std::filesystem;
  char tmpl[] = "/tmp/ax_wg_XXXXXX";
  std::string dir = fs::canonical(mkdtemp(tmpl)).string();
  for (bool notes : {true, false}) {
    Feedback fb(dir);
    auto refuses = [&] {
      return !fb.refuse_write("write_file", json::Value(json::Object{{"path", "f.txt"}, {"content", "new\n"}})).empty();
    };
    auto run = [&](const char* name, json::Object in) {
      json::Value v(std::move(in));
      fb.before(name, v, notes);
      ToolResult r = run_tool(name, v, ToolContext{dir, nullptr});
      fb.after(name, v, r, nullptr, notes);
      return r;
    };
    fs::remove(dir + "/f.txt");
    CHECK(!refuses());  // a new file
    write_text(dir + "/f.txt", "");
    CHECK(!refuses());  // empty: nothing to lose
    write_text(dir + "/f.txt", "user\n");
    CHECK(refuses());  // never read
    run("edit_file", {{"path", "f.txt"}, {"old_string", "user"}, {"new_string", "edited"}});
    CHECK(refuses());  // an edit isn't a read
    run("read_file", {{"path", "f.txt"}});
    CHECK(!refuses());
    run("edit_file", {{"path", "f.txt"}, {"old_string", "edited"}, {"new_string", "edited again"}});
    CHECK(!refuses());  // only the model changed it
    write_text(dir + "/f.txt", "edited again\nUSER WORK\n");
    CHECK(refuses());
    run("bash", {{"command", "pwd"}});  // the change is reported here...
    CHECK(refuses());                   // ...and the file is still protected
    run("edit_file", {{"path", "f.txt"}, {"old_string", "edited again"}, {"new_string", "x"}});
    CHECK(refuses());  // an edit doesn't unlock it either
    run("read_file", {{"path", "f.txt"}});
    run("bash", {{"command", "echo more >> f.txt"}});
    CHECK(refuses());  // a command changed it
    run("read_file", {{"path", "./f.txt"}});
    run("write_file", {{"path", "f.txt"}, {"content", "mine\n"}});
    CHECK(!refuses());
    fb.clear();
    CHECK(refuses());
  }
  fs::remove_all(dir);
}

// A file only counts as read once all of it has been shown.
static void test_partial_reads() {
  namespace fs = std::filesystem;
  char tmpl[] = "/tmp/ax_pr_XXXXXX";
  std::string dir = fs::canonical(mkdtemp(tmpl)).string();
  Feedback fb(dir);
  auto run = [&](const char* name, json::Object in) {
    json::Value v(std::move(in));
    fb.before(name, v, false);
    ToolResult r = run_tool(name, v, ToolContext{dir, nullptr});
    fb.after(name, v, r, nullptr, false);
    return r;
  };
  auto refusal = [&] {
    return fb.refuse_write("write_file", json::Value(json::Object{{"path", "f.txt"}, {"content", "new\n"}}));
  };
  auto fill = [&](int lines, size_t width) {
    std::string s;
    for (int i = 0; i < lines; ++i) s += std::string(width, 'x') + "\n";
    write_text(dir + "/f.txt", s);
  };

  fill(5000, 5);
  run("read_file", {{"path", "f.txt"}, {"limit", 1}});
  CHECK(refusal().find("only read lines 1-1 of f.txt, which has 5000") != std::string::npos);
  run("read_file", {{"path", "f.txt"}, {"offset", 4000}});
  CHECK(refusal().find("lines 1-1, 4000-5000 of") != std::string::npos);
  run("read_file", {{"path", "f.txt"}, {"offset", 2}});
  CHECK(refusal().find("lines 1-2001, 4000-5000 of") != std::string::npos);
  run("read_file", {{"path", "f.txt"}, {"offset", 2002}, {"limit", 1998}});
  CHECK(refusal().empty());
  run("read_file", {{"path", "f.txt"}, {"limit", 1}});
  CHECK(refusal().empty());  // reading part of it again doesn't undo that
  fb.forget_content();
  CHECK(refusal().find("haven't read its current content") != std::string::npos);

  // An edit moves the lines, so a partial read before it no longer counts.
  run("read_file", {{"path", "f.txt"}, {"limit", 2000}});
  run("edit_file", {{"path", "f.txt"}, {"old_string", "xxxxx\nxxxxx\n"}, {"new_string", "yy\n"}, {"replace_all", true}});
  run("read_file", {{"path", "f.txt"}, {"offset", 2001}});
  CHECK(!refusal().empty());

  // Long output stops between lines, and only what is shown counts.
  fill(200, 1500);
  ToolResult r = run("read_file", {{"path", "f.txt"}});
  CHECK(r.text.size() <= 121000 && r.last_line > 0 && r.last_line < 200 && r.text.find("truncated") == std::string::npos);
  CHECK(r.text.find("[200 lines total; showing 1-" + std::to_string(r.last_line) + ".") != std::string::npos);
  CHECK(!refusal().empty());
  for (int i = 0; i < 5 && r.last_line < 200; ++i) r = run("read_file", {{"path", "f.txt"}, {"offset", r.last_line + 1}});
  CHECK(refusal().empty());
  fill(2, 3000);
  run("read_file", {{"path", "f.txt"}});
  CHECK(refusal().find("line 1 of f.txt is too long") != std::string::npos);

  write_text(dir + "/f.txt", "1\n2\n3\n");
  r = run("read_file", {{"path", "f.txt"}, {"offset", 4}});
  CHECK(r.is_error && r.text == "offset 4 is past the end of f.txt (3 lines)");
  CHECK(!refusal().empty());
  r = run("read_file", {{"path", "f.txt"}, {"offset", 3}});
  CHECK(!r.is_error && r.first_line == 3 && r.last_line == 3);
  fs::remove_all(dir);
}

// A write that fails must say so and leave the old content; one that works must keep everything else.
static void test_safe_writes() {
  namespace fs = std::filesystem;
  char tmpl[] = "/tmp/ax_sw_XXXXXX";
  std::string dir = fs::canonical(mkdtemp(tmpl)).string();
  const std::string f = dir + "/f.txt", old = "precious old content\n";
  auto text = [](const std::string& p) {
    std::string s;
    current_text(p, s);
    return s;
  };
  auto files = [&] { return std::distance(fs::directory_iterator(dir), fs::directory_iterator()); };
  auto mode = [](const std::string& p) {
    struct stat st {};
    stat(p.c_str(), &st);
    return st.st_mode & 07777;
  };
  const ToolContext ctx{dir, nullptr};
  std::string error;

  // A file size limit fails writes the way a full disk does: partway through.
  auto old_handler = std::signal(SIGXFSZ, SIG_IGN);
  auto limited = [&](const char* name, json::Object in) {
    rlimit was{};
    getrlimit(RLIMIT_FSIZE, &was);
    rlimit small = was;
    small.rlim_cur = 64;
    setrlimit(RLIMIT_FSIZE, &small);
    ToolResult r = run_tool(name, json::Value(std::move(in)), ctx);
    setrlimit(RLIMIT_FSIZE, &was);
    return r;
  };
  for (bool hard_link : {false, true}) {  // replaced by a rename, and in place
    write_text(f, old);
    if (hard_link) fs::create_hard_link(f, dir + "/g.txt");
    const auto before = files();
    ToolResult r = limited("write_file", {{"path", "f.txt"}, {"content", std::string(1000, 'n')}});
    CHECK(r.is_error && r.text.find("write failed") == 0 && text(f) == old && files() == before);
    r = limited("edit_file", {{"path", "f.txt"}, {"old_string", "old"}, {"new_string", std::string(1000, 'n')}});
    CHECK(r.is_error && text(f) == old && files() == before);
  }
  std::signal(SIGXFSZ, old_handler);

  CHECK(write_all(f, "linked\n", error) && text(dir + "/g.txt") == "linked\n" && fs::hard_link_count(f) == 2);
  fs::remove(dir + "/g.txt");

  chmod(f.c_str(), 0751);
  CHECK(write_all(f, "mode\n", error) && text(f) == "mode\n" && mode(f) == 0751);
  fs::create_directory(dir + "/links");
  fs::create_symlink("../f.txt", dir + "/links/a");
  fs::create_symlink("../new.txt", dir + "/links/b");
  CHECK(write_all(dir + "/links/a", "via link\n", error) && fs::is_symlink(dir + "/links/a") && text(f) == "via link\n");
  CHECK(write_all(dir + "/links/b", "new\n", error) && fs::is_symlink(dir + "/links/b") && text(dir + "/new.txt") == "new\n");
  fs::create_symlink("loop", dir + "/loop");
  CHECK(!write_all(dir + "/loop", "x", error));
  CHECK(!write_all(dir, "x", error));

  const mode_t mask = umask(022);
  CHECK(write_all(dir + "/a/b/c.txt", "deep\n", error) && text(dir + "/a/b/c.txt") == "deep\n" && mode(dir + "/a/b/c.txt") == 0644);
  umask(mask);
  CHECK(write_all("/dev/null", "x", error) && !fs::is_regular_file("/dev/null"));
#ifdef __APPLE__
  sh(dir, "xattr -w ax.test kept f.txt");
  CHECK(write_all(f, "attrs\n", error));
  ProcResult attr = run_process({"xattr", "-p", "ax.test", f}, dir, 5000);
  CHECK(attr.output.find("kept") != std::string::npos);
#endif
  if (geteuid() != 0) {
    chmod(f.c_str(), 0444);
    const std::string was = text(f);
    CHECK(!write_all(f, "x", error) && text(f) == was);  // read-only stays read-only
    chmod(f.c_str(), 0644);
    write_text(dir + "/a/f.txt", "old\n");
    chmod((dir + "/a").c_str(), 0555);
    CHECK(write_all(dir + "/a/f.txt", "in place\n", error) && text(dir + "/a/f.txt") == "in place\n");
    CHECK(!write_all(dir + "/a/none.txt", "x", error));
    chmod((dir + "/a").c_str(), 0755);
  }
  fs::remove_all(dir);
}

static void test_output_and_snapshots() {
  namespace fs = std::filesystem;
  char tmpl[] = "/tmp/ax_out_XXXXXX";
  std::string dir = fs::canonical(mkdtemp(tmpl)).string();
  // Output past the capture limit keeps its start and end, and counts what's missing.
  ProcResult p = run_process({"/bin/bash", "-c", "echo FIRST; head -c 9000000 /dev/zero | tr '\\0' x; echo LAST"}, dir, 20000);
  CHECK(p.code == 0 && p.output.rfind("FIRST\n", 0) == 0);
  CHECK(p.output.size() == 4u << 20 && p.output.substr(p.output.size() - 5) == "LAST\n");
  CHECK(p.output.size() + p.dropped == 9000000 + 11);
  ToolResult r = run_tool("bash", json::Value(json::Object{{"command", "echo FIRST; head -c 9000000 /dev/zero | tr '\\0' x; echo LAST; exit 3"}}),
                          ToolContext{dir, nullptr});
  CHECK(r.is_error && r.text.rfind("FIRST", 0) == 0 && r.text.find("LAST\n\n[full output: ") != std::string::npos &&
        r.text.find("\n[exit code: 3]") != std::string::npos);
  CHECK(r.text.find("[" + std::to_string(9000000 + 11 - 30000) + " characters truncated]") != std::string::npos);
  p = run_process({"/bin/bash", "-c", "head -c 3000000 /dev/zero | tr '\\0' x"}, dir, 20000);
  CHECK(p.output.size() == 3000000 && p.dropped == 0);  // under the limit: complete
  // A sink can stop a process that would never end.
  size_t got = 0;
  p = run_process({"/bin/bash", "-c", "while :; do echo x; done"}, dir, 20000, nullptr, {},
                  [&](std::string_view s) { return (got += s.size()) < 100000; });
  CHECK(got >= 100000 && !p.timed_out && p.output.empty());

  // A file list bigger than the capture limit is still tracked; past the file limit, the model is told.
  // Index entries are enough to make git list this many paths.
  sh(dir, "git init -q && b=$(echo x | git hash-object -w --stdin) && d=$(printf 'd%.0s' {1..60}) && "
          "for i in {1..70000}; do echo \"100644 $b\t$d/$i\"; done | sed $'s/\\\\t/\\t/' | git update-index --index-info && "
          "echo x > real.txt");
  Snapshot snap = take_snapshot(dir);
  CHECK(snap.ok && snap.git && snap.files.count("real.txt"));
  sh(dir, "b=$(echo x | git hash-object --stdin); for i in {1..31000}; do echo \"100644 $b\t$i\"; done | "
          "sed $'s/\\\\t/\\t/' | git update-index --index-info");
  snap = take_snapshot(dir);
  CHECK(!snap.ok && snap.problem.find("more than 100000 files") != std::string::npos);
  Feedback fb(dir);
  json::Value c(json::Object{{"command", "true && true"}});
  for (bool first : {true, false}) {
    fb.before("bash", c);
    ToolResult t = run_tool("bash", c, ToolContext{dir, nullptr});
    fb.after("bash", c, t, nullptr);
    CHECK((t.text.find("File changes were not tracked") != std::string::npos) == first);
  }
  fs::remove_all(dir);
}

// Back-to-back commands share a snapshot, but only when nothing else happened in between.
static void test_snapshot_reuse() {
  namespace fs = std::filesystem;
  char tmpl[] = "/tmp/ax_re_XXXXXX";
  std::string dir = fs::canonical(mkdtemp(tmpl)).string();
  write_text(dir + "/read.txt", "one\n");
  Feedback fb(dir);
  Processes procs;
  auto run = [&](const char* name, json::Object in, bool back_to_back, bool notes = true) {
    json::Value v(std::move(in));
    fb.before(name, v, notes, back_to_back);
    ToolResult r = run_tool(name, v, ToolContext{dir, nullptr, &procs});
    fb.after(name, v, r, nullptr, notes);
    return r.text;
  };
  auto bash = [&](const char* cmd, bool back_to_back, bool notes = true) {
    return run("bash", {{"command", cmd}}, back_to_back, notes);
  };
  auto has = [](const std::string& s, const char* part) { return s.find(part) != std::string::npos; };
  const char* kReused = "while this command ran or just before it: ";
  const char* kFresh = "while this command ran: ";

  // Reused: each command's changes are reported once, and so is a change in the gap.
  std::string t = bash("true; echo > a", true);
  CHECK(has(t, kFresh) && has(t, "new a"));  // nothing to reuse yet
  t = bash("true; echo > b", true);
  CHECK(has(t, kReused) && has(t, "1 file changed") && has(t, "new b"));
  write_text(dir + "/gap", "x");
  t = bash("true; rm a", true);
  CHECK(has(t, kReused) && has(t, "2 files changed") && has(t, "new gap") && has(t, "deleted a"));
  CHECK(!has(bash("true; true", true), "[ax]"));

  // Not reused unless the caller says so, or once anything else ran: the gap isn't this command's.
  for (int i = 0; i < 5; ++i) {
    bash("true; true", false);
    if (i == 1) run("read_file", {{"path", "read.txt"}}, true);
    if (i == 2) bash("ls", true);  // read-only: no snapshot
    if (i == 3) bash("true; true", true, false);  // notes off: no snapshot
    if (i == 4) fb.clear();
    std::string gap = "gap" + std::to_string(i);
    write_text(dir + "/" + gap, "x");
    t = bash("true; echo x >> b", i != 0);
    CHECK(has(t, kFresh) && has(t, "1 file changed") && !has(t, gap.c_str()));
  }

  // A file the model read that changed in the gap is reported as changed outside its tools, once.
  run("read_file", {{"path", "read.txt"}}, false);
  bash("true; true", false);
  write_text(dir + "/read.txt", "changed by the user\n");
  t = bash("true; echo x >> b", true);
  CHECK(has(t, kFresh) && has(t, "1 file changed") && has(t, "Changed outside your tools since you last read them: read.txt"));
  CHECK(!has(t, "modified read.txt"));

  // A command that keeps running can change files in the gap too.
  t = run("bash", {{"command", "until [ -e go ]; do sleep 0.01; done; echo > made; sleep 300"}, {"wait_ms", 100}}, false);
  CHECK(has(t, "still running") && !has(t, "changed while"));
  write_text(dir + "/go", "x");
  for (int i = 0; i < 1000 && !fs::exists(dir + "/made"); ++i) usleep(10000);
  t = bash("true; true", true);
  CHECK(has(t, kReused) && has(t, "2 files changed") && has(t, "new go") && has(t, "new made"));
  CHECK(!has(bash("true; true", true), "[ax]"));  // reported once
  procs.stop_all();

  // A failed snapshot isn't reused.
  sh(dir, "git init -q && b=$(echo x | git hash-object -w --stdin) && for i in {1..100001}; do "
          "echo \"100644 $b\t$i\"; done | sed $'s/\\\\t/\\t/' | git update-index --index-info");
  CHECK(has(bash("true; true", false), "were not tracked"));
  fs::remove(dir + "/.git/index");
  t = bash("true; echo > c", true);
  CHECK(has(t, kFresh) && has(t, "1 file changed") && has(t, "new c"));
  fs::remove_all(dir);
}

// How run_process notices that a command ended, with and without its output still open.
static void test_process_exit() {
  using Clock = std::chrono::steady_clock;
  auto bash = [](const char* cmd, long timeout_ms = 20000, const std::atomic<bool>* cancel = nullptr) {
    return run_process({"/bin/bash", "-c", cmd}, "/tmp", timeout_ms, cancel);
  };
  auto ms_since = [](Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
  };
  auto next_fd = [] {
    int fd = open("/dev/null", O_RDONLY);
    close(fd);
    return fd;
  };
  const int first_fd = next_fd();

  // Output closes just before the exit: no fixed sleep. The best of several runs, so a busy machine can't fail it.
  double best = 1e9;
  for (int i = 0; i < 20; ++i) {
    auto t = Clock::now();
    ProcResult p = bash("exec >&- 2>&-; /bin/sleep 0.002; exit 7");
    best = std::min(best, ms_since(t));
    CHECK(p.code == 7 && !p.timed_out && !p.interrupted);
  }
  CHECK(best < 18);

  // A background job that keeps the output open doesn't hold up the result.
  auto t = Clock::now();
  ProcResult p = bash("sleep 5 & echo hi");
  CHECK(p.code == 0 && p.output == "hi\n" && !p.timed_out && ms_since(t) < 3000);

  // Timeouts and cancelling kill the command, whether or not its output is still open.
  for (const char* cmd : {"echo hi; sleep 10", "echo hi; exec >&- 2>&-; sleep 10"}) {
    t = Clock::now();
    p = bash(cmd, 200);
    CHECK(p.timed_out && !p.interrupted && p.code == 128 + SIGKILL && p.output == "hi\n" && ms_since(t) < 5000);

    std::atomic<bool> cancel{false};
    std::thread later([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      cancel = true;
    });
    t = Clock::now();
    p = bash(cmd, 20000, &cancel);
    later.join();
    CHECK(p.interrupted && !p.timed_out && p.code == 128 + SIGKILL && p.output == "hi\n" && ms_since(t) < 5000);
  }
  CHECK(bash("kill -TERM $$").code == 128 + SIGTERM);

  // If the exit status can't be collected, the call still ends, and not as a success.
  auto old = std::signal(SIGCHLD, SIG_IGN);
  p = bash("echo hi", 5000);
  std::signal(SIGCHLD, old);
  CHECK(p.output == "hi\n" && p.code == 127);

  for (int i = 0; i < 100; ++i) bash("exit 0");
  CHECK(next_fd() == first_fd);  // nothing leaked
}

static std::string flat(const std::vector<DiffLine>& lines) {
  std::string s;
  for (const auto& l : lines) s += std::string(1, l.kind) + l.text + "\n";
  return s;
}

// Approvals show everything, and text can't hide part of itself.
static void test_approval_details() {
  namespace fs = std::filesystem;
  char tmpl[] = "/tmp/ax_ap_XXXXXX";
  std::string dir = fs::canonical(mkdtemp(tmpl)).string();
  std::string longcmd = "echo " + std::string(500, 'a') + "\n\nrm -rf x";
  CHECK(flat(approval_details("bash", json::Value(json::Object{{"command", longcmd}}), dir)) ==
        " $ echo " + std::string(500, 'a') + "\n   \n   rm -rf x\n");
  std::string mcp = flat(approval_details("mcp__s__t", json::Value(json::Object{{"a", std::string(5000, 'x') + "END"}}), dir));
  CHECK(mcp.find("END") != std::string::npos);

  write_text(dir + "/f", "1\n2\n3\n4\n5\n6\n7\n8\n9\n");
  fs::create_symlink(dir + "/f", dir + "/l");
  std::string d = flat(approval_details("write_file", json::Value(json::Object{{"path", "l"}, {"content", "1\n2\n3\n4\nX\n6\n7\n8\n9"}}), dir));
  CHECK(d == "~" + dir + "/l -> " + dir + "/f\n 2\n 3\n 4\n-5\n+X\n 6\n 7\n 8\n~(removes the newline at the end)\n");
  std::string big;
  for (int i = 0; i < 500; ++i) big += std::to_string(i) + "\n";
  d = flat(approval_details("write_file", json::Value(json::Object{{"path", "n"}, {"content", big}}), dir));
  CHECK(d.find("~(new file)") != std::string::npos && d.find("+499\n") != std::string::npos && d.find("+250\n") != std::string::npos);
  d = flat(approval_details("edit_file", json::Value(json::Object{{"path", "f"}, {"old_string", "5"}, {"new_string", "Y"}, {"replace_all", true}}), dir));
  CHECK(d == "~" + dir + "/f\n~(replaces every occurrence)\n-5\n+Y\n");
  CHECK(flat(line_diff("a\na\n", "a\n")) == " a\n-a\n" && flat(line_diff("a\n", "a\n")) == "~(no changes)\n");

  CHECK(visible("a\x1b[8mb\rc\x7f\b") == "a\\x1b[8mb\\x0dc\\x7f\\x08");
  CHECK(visible("x\xe2\x80\xaey\xe2\x80\x8bz\xc2\x9b") == "x\\u202ey\\u200bz\\u009b");
  CHECK(visible("caf\xc3\xa9 \xe2\x9c\x93 \xf0\x9f\x98\x80\n\tok\r\n\xff") == "caf\xc3\xa9 \xe2\x9c\x93 \xf0\x9f\x98\x80\n\tok\r\n\xff");
  fs::remove_all(dir);
}

static void test_login_env() {
  CHECK(merge_path("/usr/bin:/bin", "/opt/homebrew/bin:/usr/bin:/bin") == "/opt/homebrew/bin:/usr/bin:/bin");
  // The editor's own entries come first, even when the shell's PATH kept them further back.
  CHECK(merge_path("/venv/bin:/usr/bin", "/brew/bin:/venv/bin:/usr/bin") == "/venv/bin:/brew/bin:/usr/bin");
  // Nothing new: the order must not change.
  CHECK(merge_path("/usr/bin:/brew/bin", "/brew/bin:/usr/bin") == "/usr/bin:/brew/bin");
  // Entries that depend on the current folder would run the workspace's programs.
  CHECK(merge_path("/usr/bin", ".::bin:/brew/bin") == "/brew/bin:/usr/bin");

  EnvList vars;
  const std::string z(1, '\0');
  CHECK(parse_env_dump("Welcome!\nMARKA=1" + z + "B=x\ny=z" + z + "bad name=1" + z + "MARKbye", "MARK", vars));
  CHECK(vars.size() == 2 && vars[0].second == "1" && vars[1].first == "B" && vars[1].second == "x\ny=z");
  CHECK(!parse_env_dump("MARKA=1" + z, "MARK", vars) && !parse_env_dump("MARKA=1MARK", "MARK", vars));
  CHECK(!parse_env_dump("", "MARK", vars) && !parse_env_dump("MARKMARK", "MARK", vars));

  for (const char* name : {"ANTHROPIC_API_KEY", "ANTHROPIC_AUTH_TOKEN", "ANTHROPIC_BASE_URL", "AX_T_NEW"}) unsetenv(name);
  setenv("AX_T_SET", "editor", 1);
  const EnvList login = {{"AX_T_SET", "shell"}, {"AX_T_NEW", "1"}, {"SHLVL", "9"}, {"ANTHROPIC_BASE_URL", "http://other"}};
  auto has = [&](const char* name) {
    for (const auto& [k, v] : login_env_changes(login))
      if (k == name) return true;
    return false;
  };
  CHECK(has("AX_T_NEW") && has("ANTHROPIC_BASE_URL") && !has("AX_T_SET") && !has("PWD"));
  setenv("ANTHROPIC_API_KEY", "", 1);  // set but empty still counts
  CHECK(has("AX_T_NEW") && !has("ANTHROPIC_BASE_URL"));
  unsetenv("ANTHROPIC_API_KEY");
  unsetenv("AX_T_SET");

  // A new session has no controlling terminal, and a timeout still kills it.
  ProcResult r = run_process({"/bin/sh", "-c", "(: < /dev/tty) 2>/dev/null && echo tty || echo none"}, "/", 5000, nullptr, {}, {}, true);
  CHECK(r.code == 0 && r.output == "none\n");
  r = run_process({"/bin/sh", "-c", "sleep 30 & wait"}, "/", 200, nullptr, {}, {}, true);
  CHECK(r.timed_out);
}

// Child processes don't get providers' keys unless the user, or whoever starts them, says so.
static void test_withheld_keys() {
  const std::vector<std::string> keys = provider_keys();
  CHECK(std::find(keys.begin(), keys.end(), "ANTHROPIC_AUTH_TOKEN") != keys.end() && keys.size() >= 6);
  std::map<std::string, std::string> saved;
  for (const std::string& k : keys) {
    if (const char* v = std::getenv(k.c_str())) saved[k] = v;
    setenv(k.c_str(), ("secret-" + k).c_str(), 1);
  }
  const char* pass = std::getenv("AX_PASS_KEYS");
  const std::string saved_pass = pass ? pass : "";
  unsetenv("AX_PASS_KEYS");
  setenv("OPENAI_API_KEY_FILE", "kept", 1);  // only whole names match

  auto child = [](const EnvList& env = {}) { return run_process({"/usr/bin/env"}, "/", 5000, nullptr, env).output; };
  std::string out = child();
  CHECK(out.find("secret-") == std::string::npos && out.find("OPENAI_API_KEY_FILE=kept\n") != std::string::npos);
  CHECK(out.find("PATH=") != std::string::npos);
  CHECK(child({{"OPENAI_API_KEY", "given"}}).find("OPENAI_API_KEY=given\n") != std::string::npos);

  setenv("AX_PASS_KEYS", " OPENAI_API_KEY,XAI_API_KEY\tNOT_A_KEY,", 1);
  out = child();
  CHECK(out.find("secret-OPENAI_API_KEY\n") != std::string::npos && out.find("secret-XAI_API_KEY\n") != std::string::npos);
  CHECK(out.find("secret-ANTHROPIC") == std::string::npos && out.find("secret-OPENCODE") == std::string::npos);
  for (const char* none : {"", " , ", "1", "*", "openai_api_key"}) {
    setenv("AX_PASS_KEYS", none, 1);
    CHECK(child().find("secret-") == std::string::npos);
  }

  if (pass) setenv("AX_PASS_KEYS", saved_pass.c_str(), 1);
  else unsetenv("AX_PASS_KEYS");
  unsetenv("OPENAI_API_KEY_FILE");
  for (const std::string& k : keys) {
    if (saved.count(k)) setenv(k.c_str(), saved[k].c_str(), 1);
    else unsetenv(k.c_str());
  }
}

static void test_line_endings() {
  namespace fs = std::filesystem;
  char tmpl[] = "/tmp/ax_eol_XXXXXX";
  std::string dir = fs::canonical(mkdtemp(tmpl)).string();
  // Edits a file holding `data`; returns its new content, or "error: ..." (checking it is untouched).
  auto edit = [&](const std::string& data, const std::string& a, const std::string& b, bool all = false) {
    write_text(dir + "/f", data);
    ToolResult r = run_tool("edit_file", json::Value(json::Object{{"path", "f"}, {"old_string", a}, {"new_string", b}, {"replace_all", all}}),
                            ToolContext{dir, nullptr});
    std::string now;
    current_text(dir + "/f", now);
    if (r.is_error) CHECK(now == data);
    return r.is_error ? "error: " + r.text : now;
  };
  const std::string crlf = "one\r\ntwo\r\nthree\r\n";
  CHECK(edit(crlf, "one\ntwo", "1\n2") == "1\r\n2\r\nthree\r\n");
  CHECK(edit(crlf, "one\r\ntwo", "1\r\n2") == "1\r\n2\r\nthree\r\n");
  CHECK(edit(crlf, "two", "2\nextra") == "one\r\n2\r\nextra\r\nthree\r\n");  // one line becomes two
  CHECK(edit(crlf, "\ntwo", "\n2") == "one\r\n2\r\nthree\r\n");               // starts inside a \r\n
  CHECK(edit(crlf, "two\n", "") == "one\r\nthree\r\n");
  CHECK(edit(crlf, "two\r", "2") == "one\r\n2\r\nthree\r\n");                 // copied up to the \r
  CHECK(edit(crlf, "two\r", "2\r") == "one\r\n2\r\nthree\r\n");
  CHECK(edit("a\r\nb", "b", "b\nc") == "a\r\nb\r\nc");                        // no newline at the end
  CHECK(edit("x\r\ny\r\nx\r\ny\r\n", "x\ny", "z\nw", true) == "z\r\nw\r\nz\r\nw\r\n");
  // \n files: unchanged behavior, and \r\n in old_string still matches.
  CHECK(edit("a\nb\n", "a\nb", "1\n2") == "1\n2\n");
  CHECK(edit("a\nb\n", "a\r\nb", "1\r\n2") == "1\n2\n");
  CHECK(edit("a\nb\n", "a", "a\r\n") == "a\r\n\nb\n");                          // deliberate
  // Mixed files: each match keeps its own ending, and the rest isn't touched.
  CHECK(edit("a\r\nb\r\n--\na\nb\n", "a\nb", "1\n2", true) == "1\r\n2\r\n--\n1\n2\n");
  CHECK(edit("a\r\nb\r\n--\na\nb\n", "a\nb", "1\n2").find("appears 2 times") != std::string::npos);
  CHECK(edit("a\r\nb\nc\n", "c", "c\nd") == "a\r\nb\nc\nd\n");
  // Lone \r and bytes that aren't UTF-8 are kept.
  CHECK(edit("a\rb\r\r\nc\xff\r\nd\r\n", "d", "D") == "a\rb\r\r\nc\xff\r\nD\r\n");
  CHECK(edit(crlf, "one\r\n", "one\n").find("no change") != std::string::npos);
  CHECK(edit(crlf, "four\n", "x").find("not found") != std::string::npos);
  fs::remove_all(dir);
}

static void test_instructions() {
  namespace fs = std::filesystem;
  char tmpl[] = "/tmp/ax_in_XXXXXX";
  const std::string base = fs::canonical(mkdtemp(tmpl)).string(), repo = base + "/repo";
  const char* old_home = std::getenv("HOME");
  const std::string saved = old_home ? old_home : "";
  setenv("HOME", (base + "/home").c_str(), 1);
  for (const char* d : {"/home/.ax", "/repo/.git", "/repo/app/src/deep", "/repo/lib", "/repo/both", "/repo/pipe",
                        "/repo/out", "/repo/secret", "/repo/linked", "/repo/big"})
    fs::create_directories(base + d);
  write_text(base + "/AGENTS.md", "ABOVE");
  write_text(base + "/home/.ax/AGENTS.md", "USER");
  write_text(repo + "/AGENTS.md", "ROOT");
  write_text(repo + "/app/CLAUDE.md", "APP");
  write_text(repo + "/app/src/AGENTS.md", "SRC");
  write_text(repo + "/lib/CLAUDE.md", "LIB");
  write_text(repo + "/both/AGENTS.md", "FIRST");
  write_text(repo + "/both/CLAUDE.md", "SECOND");
  auto has = [](const Instructions::Loaded& l, const char* s) { return l.text.find(s) != std::string::npos; };
  auto input = [](const std::string& path) { return json::Value(json::Object{{"path", path}}); };

  Instructions in(repo + "/app");
  Instructions::Loaded l = in.start();
  CHECK(l.paths.size() == 3 && l.warnings.empty() && has(l, "USER") && has(l, "ROOT") && has(l, "APP"));
  CHECK(!has(l, "ABOVE") && !has(l, "SRC"));
  CHECK(l.text.find("USER") < l.text.find("ROOT") && l.text.find("ROOT") < l.text.find("APP"));
  CHECK(in.start().text.empty());

  l = in.for_tool("read_file", input("src/deep/x.c"));
  CHECK(has(l, "SRC") && !has(l, "ROOT") && l.paths.size() == 1);
  CHECK(in.for_tool("edit_file", input("src/y.c")).text.empty());
  CHECK(in.for_tool("bash", json::Value(json::Object{{"command", "cat ../lib/x"}})).text.empty());
  CHECK(in.for_tool("read_file", input(base + "/x")).text.empty());  // outside the repository
  CHECK(in.for_tool("read_file", input("../lib/CLAUDE.md")).text.empty());  // just read in full
  l = in.for_tool("read_file", input("../both/CLAUDE.md"));
  CHECK(has(l, "FIRST") && !has(l, "SECOND"));
  in.reset();  // as after compaction
  CHECK(has(in.start(), "ROOT") && has(in.for_tool("read_file", input("src/y.c")), "SRC"));

  // Nothing outside the project or secret is sent, and nothing hangs.
  write_text(base + "/outside.txt", "OUTSIDE");
  write_text(repo + "/.env", "SECRET");
  fs::create_symlink(base + "/outside.txt", repo + "/out/AGENTS.md");
  write_text(repo + "/out/CLAUDE.md", "FALLBACK");
  fs::create_symlink(repo + "/.env", repo + "/secret/AGENTS.md");
  CHECK(mkfifo((repo + "/pipe/AGENTS.md").c_str(), 0600) == 0);
  for (const char* d : {"out", "secret", "pipe"}) {
    l = in.for_tool("read_file", input("../" + std::string(d) + "/x"));
    CHECK(l.text.empty() && l.warnings.size() == 1);
  }
  fs::create_symlink("../lib/CLAUDE.md", repo + "/linked/AGENTS.md");  // links inside the project are fine
  CHECK(has(in.for_tool("read_file", input("../linked/x")), "LIB"));
  fs::create_directory_symlink(base + "/home", repo + "/away");
  CHECK(in.for_tool("read_file", input("../away/x")).text.empty());

  std::string big;
  while (big.size() < 40 * 1024) big += "caf\xc3\xa9 ";
  write_text(repo + "/big/AGENTS.md", big + "END");
  l = in.for_tool("read_file", input("../big/x"));
  CHECK(l.text.size() < 34 * 1024 && has(l, "Cut off here") && !has(l, "END") && l.warnings.size() == 1);
  CHECK(json::Value(l.text).dump().find("\xef\xbf\xbd") == std::string::npos);  // not cut inside a character

  Instructions none(base + "/missing");
  CHECK(none.for_tool("read_file", input("x")).text.empty());
  if (old_home) setenv("HOME", saved.c_str(), 1);
  else unsetenv("HOME");
  fs::remove_all(base);
}

static void test_tty_cleaner() {
  auto clean = [](const std::string& in) {
    std::string whole, bytes;
    TtyCleaner a, b;
    a.feed(in, whole);
    a.flush(whole);
    for (char c : in) b.feed(std::string_view(&c, 1), bytes);  // split anywhere
    b.flush(bytes);
    CHECK(whole == bytes);
    return whole;
  };
  CHECK(clean("a\r\nb\r\r\nc") == "a\nb\nc");
  CHECK(clean("10%\r50%\r100%\r\ndone\r\n") == "100%\ndone\n");
  CHECK(clean("\x1b[?2004h\x1b[1;31mred\x1b[0m \x1b]0;title\x07x\x1b]8;;http://u\x1b\\link\x1b(B!") == "red xlink!");
  CHECK(clean("abx\b \bc\xc3\xa9\bd\a\x0e\t.") == "abcd\t.");
  CHECK(clean("\b\b\x1b[2Kok") == "ok");
  CHECK(clean(std::string(10000, 'x')).size() == 10000);
}

static void test_processes() {
  namespace fs = std::filesystem;
  using Clock = std::chrono::steady_clock;
  char tmpl[] = "/tmp/ax_proc_XXXXXX";
  const std::string dir = fs::canonical(mkdtemp(tmpl)).string();
  std::atomic<bool> cancel{false};
  auto next_fd = [] {
    int fd = open("/dev/null", O_RDONLY);
    close(fd);
    return fd;
  };
  auto has = [](const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; };
  auto read = [&](const std::string& name) {
    std::string s;
    current_text(name[0] == '/' ? name : dir + "/" + name, s);
    return s;
  };
  auto ms_since = [](Clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count();
  };
  auto alive = [&](const std::string& file) {
    const pid_t pid = std::atoi(read(file).c_str());
    return pid > 0 && kill(pid, 0) == 0;
  };
  auto gone_soon = [&](const std::string& file) {  // an orphan takes a moment to be reaped
    for (int i = 0; i < 100 && alive(file); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    return !read(file).empty() && !alive(file);
  };
  const int first_fd = next_fd();
  {
    Processes procs;
    const ToolContext ctx{dir, &cancel, &procs};
    auto bash = [&](const std::string& cmd, double wait = 20000, bool tty = false) {
      return run_tool("bash", json::Value(json::Object{{"command", cmd}, {"wait_ms", wait}, {"tty", tty}}), ctx);
    };
    auto control = [&](int id, json::Object more = {}) {
      json::Object in{{"id", id}};
      for (auto& kv : more) in.push_back(kv);
      return run_tool("process", json::Value(std::move(in)), ctx);
    };
    auto type = [&](int id, const std::string& text, double wait = 5000) {
      return control(id, {{"input", text}, {"wait_ms", wait}});
    };
    auto id_of = [&](const ToolResult& r) {
      const size_t at = r.text.rfind("[process ");
      CHECK(at != std::string::npos);
      return at == std::string::npos ? 0 : std::atoi(r.text.c_str() + at + 9);
    };

    // Commands that finish.
    ToolResult r = bash("echo out; echo err >&2; exit 3");
    CHECK(r.is_error && r.text == "out\nerr\n\n[exit code: 3]");
    r = bash("kill -9 $$");
    CHECK(r.is_error && has(r.text, "[exit code: 137]"));
    CHECK(bash("true").text == "(no output)" && procs.log_dir().empty());
    CHECK(bash("cat; (: < /dev/tty) 2>/dev/null || echo none").text == "none\n");
    CHECK(bash("exec >&- 2>&-; sleep 0.1; exit 7").text == "(no output)\n[exit code: 7]");
    double best = 1e9;
    for (int i = 0; i < 20; ++i) {
      auto t = Clock::now();
      bash("exit 0");
      best = std::min(best, std::chrono::duration<double, std::milli>(Clock::now() - t).count());
    }
    CHECK(best < 40);
    CHECK(procs.list().empty() && procs.news().empty());

    // One that outlives its wait keeps going, and nothing is lost or repeated.
    r = bash("echo one; sleep 0.6; echo two; exit 4", 200);
    int id = id_of(r);
    CHECK(!r.is_error && r.text.rfind("one\n", 0) == 0 && has(r.text, "still running; full output: "));
    CHECK(procs.list().size() == 1);
    CHECK(has(control(id).text, "(no new output)"));
    r = control(id, {{"wait_ms", 5000}});
    CHECK(r.is_error && r.text.rfind("two\n", 0) == 0 && has(r.text, "ended with exit code 4"));
    CHECK(procs.news().empty() && procs.list().empty());
    r = control(id);
    CHECK(!r.is_error && has(r.text, "ended with exit code 4"));
    CHECK(control(id, {{"stop", true}}).is_error);
    CHECK(read(procs.log_dir() + "/" + std::to_string(id) + ".log") == "one\ntwo\n");

    // If the model doesn't ask, it is told once, with the reason for a failure.
    id = id_of(bash("sleep 0.2; echo why it failed; exit 5", 0));
    CHECK(procs.news().empty());
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    std::string news = procs.news();
    CHECK(has(news, "process " + std::to_string(id) + " (sleep 0.2") && has(news, "exit code 5") && has(news, "why it failed"));
    CHECK(procs.news().empty());
    procs.forget();
    CHECK(has(procs.news(), "exit code 5") && procs.news().empty());

    // A background job can still write after its shell exits.
    r = bash("(sleep 0.5; echo late && echo ok > wrote) & echo started");
    id = id_of(r);
    CHECK(!r.is_error && has(r.text, "started") && has(r.text, "exited with code 0, but background jobs"));
    r = control(id, {{"wait_ms", 5000}});
    CHECK(r.text.rfind("late\n", 0) == 0 && has(r.text, "ended with exit code 0") && read("wrote") == "ok\n");

    // Big output: the result shows both ends and where the rest is. Disk use has a limit.
    r = bash("seq 1 20000");
    const std::string dir_prefix = "[full output: " + procs.log_dir() + "/";
    CHECK(r.text.rfind("1\n2\n", 0) == 0 && has(r.text, "\n20000\n") && has(r.text, "characters truncated") && has(r.text, dir_prefix));
    std::string path = r.text.substr(r.text.find(dir_prefix) + 14);
    path.resize(path.find(']'));
    std::string expect;
    for (int i = 1; i <= 20000; ++i) expect += std::to_string(i) + "\n";
    CHECK(read(path) == expect);
    r = bash("echo FIRST; head -c 30000000 /dev/zero | tr '\\0' x; echo LAST");
    CHECK(has(r.text, "[start of the output: ") && has(r.text, "-recent.log") && has(r.text, "bytes between them"));
    uintmax_t used = 0, largest = 0;
    for (const auto& f : fs::directory_iterator(procs.log_dir())) {
      used += f.file_size();
      largest = std::max(largest, f.file_size());
    }
    CHECK(largest == 16u << 20 && used < (18u << 20));
    CHECK((fs::status(procs.log_dir()).permissions() & fs::perms(0077)) == fs::perms::none);
    for (int i = 0; i < 25; ++i) bash("seq 1 10000");
    size_t logs = 0;
    for (const auto& f : fs::directory_iterator(procs.log_dir())) logs += f.is_regular_file();
    CHECK(logs == 20);

    // A character isn't cut in two between reports.
    id = id_of(bash("printf 'a\\xc3'; sleep 0.6; printf '\\xa9b'", 300));
    r = control(id, {{"wait_ms", 5000}});
    CHECK(r.text.rfind("\xc3\xa9" "b", 0) == 0);

    // Typing: prompts, Enter, hidden input, Ctrl-C, and a shell that keeps its state.
    r = bash("read -r -p 'name? ' x; echo \"hi $x\"; stty size; stty -echo; read -r y; echo got ${#y}", 20000, true);
    id = id_of(r);
    CHECK(r.text.rfind("name? \n[process ", 0) == 0 && has(r.text, "running in a terminal"));
    CHECK(has(procs.about(json::Value(json::Object{{"id", id}})), "read -r -p"));
    r = type(id, "bob\r\n");
    CHECK(has(r.text, "hi bob\n40 120\n") && !has(r.text, "\r") && !r.is_error);
    r = type(id, "secret\n");
    CHECK(has(r.text, "got 6") && !has(r.text, "secret") && has(r.text, "ended with exit code 0"));
    CHECK(type(id, "x").is_error);

    r = bash("PS1='$ ' exec bash --norc --noprofile -i", 20000, true);
    id = id_of(r);
    type(id, "cd / && V=kept\n");
    CHECK(has(type(id, "echo \"$PWD $V\"\n").text, "\n/ kept\n"));
    const auto t0 = Clock::now();
    type(id, "sleep 60\n", 300);
    r = type(id, std::string("\x03"));
    CHECK(has(type(id, "echo back\n").text, "\nback\n") && ms_since(t0) < 15000);
    type(id, "sleep 300 & echo $! > " + dir + "/job\n");
    CHECK(alive("job"));
    r = control(id, {{"stop", true}});
    CHECK(!r.is_error && has(r.text, ": stopped") && gone_soon("job"));  // it was in its own process group

    // The terminal would silently cut this line short.
    id = id_of(bash("stty -echo; while read -r x; do echo len=${#x}; done", 500, true));
    r = type(id, std::string(3000, 'a') + "\n");
    CHECK(r.is_error && has(r.text, "Nothing was sent"));
    CHECK(has(type(id, std::string(1000, 'a') + "\n").text, "len=1000"));
    std::string lines;
    for (int i = 0; i < 40; ++i) lines += std::string(200, 'b') + "\n";  // more than the terminal holds at once
    r = type(id, lines);
    size_t got = 0;
    for (size_t at = 0; (at = r.text.find("len=200\n", at)) != std::string::npos; ++at) ++got;
    CHECK(!r.is_error && got == 40);
    type(id, "\x04");
    procs.news();

    // Stopping: everything in the session, after the same chance to clean up.
    r = bash("trap '' TERM; echo $$ > stubborn; (trap '' TERM; echo $BASHPID > quiet_job; sleep 300) > /dev/null 2>&1 & "
             "while :; do sleep 1; done", 500);
    auto t = Clock::now();
    if (read("quiet_job") == "\n") sh(dir, "pgrep -P $(cat stubborn) | head -1 > quiet_job");  // bash 3.2 has no BASHPID
    CHECK(alive("stubborn"));
    r = control(id_of(r), {{"stop", true}});
    CHECK(has(r.text, ": stopped") && ms_since(t) < 6000 && gone_soon("stubborn") && gone_soon("quiet_job"));
    r = bash("(trap 'sleep 0.5; echo clean > cleaned; exit' TERM; echo ready > ready; while :; do sleep 0.1; done) "
             "> /dev/null 2>&1 & while :; do sleep 0.1; done", 500);
    CHECK(read("ready") == "ready\n");
    control(id_of(r), {{"stop", true}});
    CHECK(read("cleaned") == "clean\n");

    // Output held open by something that left the session can't block a stop.
    r = bash("python3 -c 'import os,time\nif os.fork(): os._exit(0)\nos.setsid()\n"
             "open(\"escaped\",\"w\").write(str(os.getpid()))\ntime.sleep(60)'", 3000);
    t = Clock::now();
    CHECK(has(r.text, "background jobs"));
    r = control(id_of(r), {{"stop", true}});
    CHECK(has(r.text, ": stopped") && ms_since(t) < 2000 && alive("escaped"));
    kill(std::atoi(read("escaped").c_str()), SIGKILL);

    // Cancelling stops a command being run, but only the wait for a process.
    auto cancel_soon = [&] {
      return std::thread([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        cancel = true;
      });
    };
    std::thread later = cancel_soon();
    t = Clock::now();
    r = bash("echo $$ > fg; echo hi; sleep 60");
    later.join();
    cancel = false;
    CHECK(r.is_error && has(r.text, "hi\n\n[command interrupted by user]") && ms_since(t) < 5000 && gone_soon("fg"));
    id = id_of(bash("echo $$ > bg; sleep 60", 300));
    later = cancel_soon();
    r = control(id, {{"wait_ms", 20000}});
    later.join();
    cancel = false;
    CHECK(r.is_error && has(r.text, "wait interrupted") && has(r.text, "still running") && alive("bg"));
    CHECK(procs.stop(id) && !procs.stop(999) && gone_soon("bg") && has(procs.news(), "stopped"));

    // Calls that can't work say so.
    CHECK(has(control(999).text, "There is no process 999"));
    for (json::Object bad : {json::Object{{"id", "1"}}, json::Object{{"id", 1.5}}, json::Object{}, json::Object{{"id", 1e300}}})
      CHECK(!procs.refuse(json::Value(bad)).empty());
    id = id_of(bash("sleep 60", 0));
    CHECK(has(type(id, "x").text, "tty=true") && control(id, {{"input", 5}}).is_error && control(id, {{"stop", "yes"}}).is_error);
    CHECK(control(id, {{"wait_ms", "5"}}).is_error);
    CHECK(run_tool("bash", json::Value(json::Object{{"command", "true"}, {"tty", "true"}}), ctx).is_error);
    CHECK(run_tool("bash", json::Value(json::Object{{"command", 5}}), ctx).is_error);

    for (int i = 0; i < 15; ++i) bash("sleep 60", 0);
    r = bash("echo no");
    CHECK(r.is_error && has(r.text, "Not run: 16 processes"));
    t = Clock::now();
    const std::string log_dir = procs.log_dir();
    CHECK(procs.stop_all() == 16 && ms_since(t) < 2000 && procs.list().empty() && !fs::exists(log_dir));
    CHECK(bash("echo again").text == "again\n");
    bash("echo $$ > last; sleep 60", 300);
    CHECK(alive("last"));
  }
  CHECK(gone_soon("last"));
  CHECK(next_fd() == first_fd);
  fs::remove_all(dir);
}

static void test_process_approvals() {
  namespace fs = std::filesystem;
  char tmpl[] = "/tmp/ax_pa_XXXXXX";
  const std::string base = fs::canonical(mkdtemp(tmpl)).string(), ws = base + "/ws", logs = base + "/logs";
  fs::create_directories(ws);
  fs::create_directories(logs);
  auto asks = [&](const char* name, json::Object in, const std::string& log_dir = "") {
    return tool_needs_approval(name, json::Value(std::move(in)), ws, log_dir);
  };
  CHECK(!asks("process", {{"id", 1}}) && !asks("process", {{"id", 1}, {"stop", true}}) && !asks("process", {{"id", 1}, {"input", ""}}));
  CHECK(asks("process", {{"id", 1}, {"input", "\n"}}) && asks("process", {{"id", 1}, {"input", 1}}));
  CHECK(!asks("bash", {{"command", "ls"}}) && !asks("bash", {{"command", "ls"}, {"tty", false}}));
  CHECK(asks("bash", {{"command", "ls"}, {"tty", true}}) && asks("bash", {{"command", "ls"}, {"tty", "false"}}));
  const json::Value plain(json::Object{{"command", "make"}}), tty(json::Object{{"command", "make"}, {"tty", true}});
  CHECK(always_key("bash", tty, "").empty() && !always_covers(always_key("bash", plain, ""), "bash", tty, ""));
  const json::Value typing(json::Object{{"id", 1}, {"input", "a"}});
  CHECK(always_key("process", typing, "").empty() && always_label("process", typing, "").empty());
  CHECK(flat(approval_details("process", json::Value(json::Object{{"id", 1}, {"input", "rm x\n\x03"}}), ws)) ==
        " > rm x\n   \x03\n~(without pressing Enter)\n");
  CHECK(flat(approval_details("process", json::Value(json::Object{{"id", 1}, {"input", "y\n"}}), ws)) == " > y\n");

  // Reading logs doesn't ask; following a link out of the log folder does.
  write_text(logs + "/1.log", "x");
  write_text(base + "/private.txt", "x");
  fs::create_symlink(base + "/private.txt", logs + "/2.log");
  CHECK(asks("read_file", {{"path", logs + "/1.log"}}) && !asks("read_file", {{"path", logs + "/1.log"}}, logs));
  CHECK(!asks("bash", {{"command", "grep -n x " + logs + "/1.log"}}, logs) && !asks("bash", {{"command", "tail " + logs + "/1*"}}, logs));
  CHECK(asks("read_file", {{"path", logs + "/2.log"}}, logs) && asks("bash", {{"command", "cat " + logs + "/2.log"}}, logs));
  CHECK(asks("read_file", {{"path", logs + "/../private.txt"}}, logs) && asks("write_file", {{"path", logs + "/1.log"}}, logs));
  fs::remove_all(base);
}

int main() {
  test_tty_cleaner();
  test_processes();
  test_process_approvals();
  test_login_env();
  test_withheld_keys();
  test_line_endings();
  test_instructions();
  test_sensitive_reads();
  test_always_writes();
  test_write_guard();
  test_partial_reads();
  test_safe_writes();
  test_output_and_snapshots();
  test_snapshot_reuse();
  test_process_exit();
  test_approval_details();
  test_read_only_options();
  test_feedback_safety();
  test_feedback();
  test_mcp_config();
  test_bash_rules();
  test_compaction_stream();
  test_hashes();
  test_json();
  test_sse_and_stream();
  if (failures) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::puts("all tests passed");
  return 0;
}
