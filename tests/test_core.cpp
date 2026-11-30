// Unit tests for the JSON codec, SSE parser and stream accumulator.
#include <cstdio>
#include <string>

#include "http.hpp"
#include "json.hpp"
#include "mcp.hpp"
#include "rpc.hpp"
#include "tools.hpp"
#include <cstdlib>
#include "stream.hpp"
#include "feedback.hpp"
#include <filesystem>
#include <fstream>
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

  // Same failure twice with nothing changed -> repeat note; a change in between resets it.
  c = cmd("cat missing.txt");
  for (int i = 0; i < 2; ++i) {
    fb.before("bash", c);
    r = run_tool("bash", c, ToolContext{dir, nullptr});
    fb.after("bash", c, r, nullptr);
    CHECK(r.is_error);
    CHECK((r.text.find("Identical failure") != std::string::npos) == (i == 1));
  }
  json::Value w = json::Value(json::Object{{"path", "data.json"}, {"content", "{\"a\": 1,}"}});
  fb.before("write_file", w);
  r = run_tool("write_file", w, ToolContext{dir, nullptr});
  fb.after("write_file", w, r, nullptr);
  CHECK(r.text.find("[ax check] invalid JSON") != std::string::npos);
  fb.before("bash", c);
  r = run_tool("bash", c, ToolContext{dir, nullptr});
  fb.after("bash", c, r, nullptr);
  CHECK(r.text.find("Identical failure") == std::string::npos);  // a file changed since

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

  // Repeat notes.
  Feedback fb(dir);
  auto run = [&](const char* c) {
    json::Value in(json::Object{{"command", c}});
    fb.before("bash", in);
    ToolResult r = run_tool("bash", in, ToolContext{dir, nullptr});
    fb.after("bash", in, r, nullptr);
    return r.text;
  };
  auto has = [](const std::string& t, const char* s) { return t.find(s) != std::string::npos; };
  run("cat missing");
  write_text(dir + "/unread.txt", "edited by the user\n");
  CHECK(!has(run("cat missing"), "Identical failure"));  // an unread file changed
  run("mkdir -p ignored && date > ignored/x");
  std::string t = run("cat missing");  // only an ignored file changed: say what was actually checked
  CHECK(has(t, "no changes detected in tracked or unignored files"));
  CHECK(!has(t, "will not help") && !has(t, "no workspace files changed"));
  sh(dir, "chmod +x unread.txt");
  CHECK(!has(run("cat missing"), "Identical failure"));  // permissions count as a change

  // A nested repository can't be compared, so nothing is claimed about changes.
  sh(dir, "git init -q nested && touch nested/f");
  run("cat missing2");
  t = run("cat missing2");
  CHECK(has(t, "Identical failure") && !has(t, "no changes detected"));

  // Newly ignored files still exist; they must not be reported as deleted.
  t = run("echo unlisted.txt >> .gitignore; touch unlisted.txt");
  write_text(dir + "/soon.txt", "x\n");
  t = run("echo soon.txt >> .gitignore");
  CHECK(has(t, "modified .gitignore") && !has(t, "deleted soon.txt"));

  // Auto-approved git: fine in a plain repository, with normal remotes and branches.
  fs::remove_all(dir + "/nested");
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

int main() {
  test_read_only_options();
  test_feedback_safety();
  test_feedback();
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
