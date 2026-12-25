#include "feedback.hpp"
#include "digest.hpp"
#include "process.hpp"
#include "file_io.hpp"
#include <thread>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace ax;
namespace fs = std::filesystem;
using json::Object;
using json::Value;

static void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
static bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }
static void put(const std::string& path, const std::string& text) { std::ofstream(path) << text; }
struct Workspace {
  std::string dir;
  Workspace() { char name[] = "/tmp/gx_feedback_XXXXXX"; dir = fs::canonical(mkdtemp(name)); }
  ~Workspace() { fs::remove_all(dir); }
};
struct PathEnv {
  std::string old = std::getenv("PATH") ? std::getenv("PATH") : "";
  explicit PathEnv(const std::string& path) { setenv("PATH", path.c_str(), 1); }
  ~PathEnv() { setenv("PATH", old.c_str(), 1); }
};
static void preserve_mtime(const std::string& path, const struct stat& st) {
#ifdef __APPLE__
  timespec times[] = {st.st_atimespec, st.st_mtimespec};
#else
  timespec times[] = {st.st_atim, st.st_mtim};
#endif
  check(utimensat(AT_FDCWD, path.c_str(), times, 0) == 0, "restore timestamp");
}
static ToolResult run(Feedback& fb, const std::string& dir, const std::string& name, Object input,
                      bool notes = true, bool deferred = false) {
  Value value(std::move(input));
  fb.before(name, value, notes);
  auto result = run_tool(name, value, ToolContext{dir, nullptr});
  fb.after(name, value, result, nullptr, notes, deferred);
  return result;
}

static void versions_and_guard() {
  Workspace ws;
  const auto file = ws.dir + "/a.txt";
  for (bool notes : {false, true}) {
    put(file, "old\n");
    Feedback fb(ws.dir);
    auto read = run(fb, ws.dir, "read_file", {{"path", "a.txt"}}, notes);
    check(read.file_digest == sha256("old\n"), "fingerprint matches original bytes");
    Value write(Object{{"path", "a.txt"}, {"content", "agent\n"}});
    check(fb.refuse_write("write_file", write).empty(), "fresh read allows replacement");
    auto before = take_snapshot(ws.dir);
    struct stat st{};
    stat(file.c_str(), &st);
    // Linux before 6.13 stamps ctime once per clock tick: a rewrite inside the same tick looks unchanged.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    put(file, "new\n");
    preserve_mtime(file, st);
    check(!diff_snapshots(before, take_snapshot(ws.dir)).empty(), "preserved mtime edit is detected");
    check(!fb.refuse_write("write_file", write).empty(), "preserved mtime edit is protected");
    run(fb, ws.dir, "read_file", {{"path", "a.txt"}}, notes);
    ToolContext ctx{ws.dir, nullptr};
    ctx.before_replace = [&] {
      put(file, "late user work\n");
      return fb.refuse_write("write_file", write);
    };
    auto result = run_tool("write_file", write, ctx);
    check(result.is_error, "last moment replacement check refuses a changed file");
    std::string current;
    check(current_text(file, current) && current == "late user work\n", "user bytes survive refused write");
    for (auto& entry : fs::directory_iterator(ws.dir))
      check(!entry.path().filename().string().starts_with(".serane-tmp"), "staged file cleaned up");
  }
  // Exercise the content check even when metadata is identical to the stored stamp.
  Feedback fb(ws.dir);
  Value input(Object{{"path", "a.txt"}});
  fb.before("read_file", input);
  auto result = run_tool("read_file", input, ToolContext{ws.dir, nullptr});
  result.file_digest = sha256("different bytes");
  fb.after("read_file", input, result, nullptr);
  check(has(fb.refuse_write("write_file", input), "changed since"), "digest is checked independently of metadata");
}

static void checker_outcomes_and_cache() {
  Workspace ws;
  SyntaxChecks checks;
  put(ws.dir + "/a.json", "{broken");
  check(checks.run(ws.dir + "/a.json", ws.dir, nullptr).status == CheckStatus::Failed, "invalid JSON fails");
  check(checks.run(ws.dir + "/a.ts", ws.dir, nullptr).status == CheckStatus::Skipped, "unsupported language is explicit");
  check(has(checks.run(ws.dir + "/a.cpp", ws.dir, nullptr).note, "no compile_commands"), "missing build flags are explicit");
  std::atomic<bool> cancelled{true};
  check(checks.run(ws.dir + "/a.json", ws.dir, &cancelled).status == CheckStatus::Cancelled, "cancelled check");
  fs::create_directory(ws.dir + "/bin");
  {
    PathEnv env(ws.dir + "/bin");
    put(ws.dir + "/a.py", "x = 1\n");
    check(checks.run(ws.dir + "/a.py", ws.dir, nullptr).status == CheckStatus::Skipped, "missing interpreter");
    put(ws.dir + "/bin/python3", "#!/bin/sh\nexec /bin/sleep 2\n");
    fs::permissions(ws.dir + "/bin/python3", fs::perms::owner_all);
    check(checks.run(ws.dir + "/a.py", ws.dir, nullptr, 25).status == CheckStatus::TimedOut, "checker timeout");
    put(ws.dir + "/bin/python3", "#!/bin/sh\nprintf 'x=2\\n' > '" + ws.dir + "/a.py'\n");
    check(checks.run(ws.dir + "/a.py", ws.dir, nullptr).status == CheckStatus::Stale, "changed during check is stale");
  }
  put(ws.dir + "/a.cpp", "static_assert(MARK == 2);\n");
  auto database = [&](int mark) {
    put(ws.dir + "/compile_commands.json", Value(json::Array{Value(Object{
      {"directory", ws.dir}, {"file", "a.cpp"},
      {"arguments", Value(json::Array{"c++", "-std=c++20", "-DMARK=" + std::to_string(mark), "a.cpp"})}
    })}).dump());
  };
  database(1);
  check(checks.run(ws.dir + "/a.cpp", ws.dir, nullptr).status == CheckStatus::Failed, "first compile database flags");
  struct stat st{};
  stat((ws.dir + "/compile_commands.json").c_str(), &st);
  database(2);
  preserve_mtime(ws.dir + "/compile_commands.json", st);
  check(checks.run(ws.dir + "/a.cpp", ws.dir, nullptr).status == CheckStatus::Passed, "compile cache invalidates on same-size changed flags");
}

static void coverage_coalescing_and_bounds() {
  Workspace ws;
  Feedback fb(ws.dir);
  fb.begin_batch();
  run(fb, ws.dir, "write_file", {{"path", "a.json"}, {"content", "{"}}, true, true);
  run(fb, ws.dir, "write_file", {{"path", "a.json"}, {"content", "{}"}}, true, true);
  const auto note = fb.flush(nullptr);
  check(fb.metrics().checks == 1 && !has(note, "[serane check]"), "same-file checks coalesce to final content, which passes quietly");
  run(fb, ws.dir, "write_file", {{"path", "a.json"}, {"content", "{"}}, true, true);
  check(has(fb.flush(nullptr), "invalid JSON"), "a failing check is shown");
  run(fb, ws.dir, "write_file", {{"path", "a.json"}, {"content", "{}"}}, true, true);
  check(has(fb.flush(nullptr), "valid JSON"), "the check that clears a failure is shown");
  run(fb, ws.dir, "write_file", {{"path", "a.json"}, {"content", "[]"}}, true, true);
  check(!has(fb.flush(nullptr), "[serane check]"), "later passes are quiet again");
  // Generic mutation observation is also used for direct MCP calls.
  Value input(Object{});
  fb.before("mcp__test__write", input, true, false, true);
  put(ws.dir + "/mcp.json", "{bad");
  ToolResult result{"ok", false};
  fb.after("mcp__test__write", input, result, nullptr);
  check(has(result.text, "new mcp.json") && has(result.text, "invalid JSON"), "MCP mutation reports and checks files");
  std::vector<std::string> paths;
  for (int i = 0; i < 80; ++i) {
    const auto path = "read" + std::to_string(i) + std::string(90, 'x') + ".txt";
    put(ws.dir + "/" + path, "before\n");
    run(fb, ws.dir, "read_file", {{"path", path}});
    paths.push_back(path);
  }
  for (const auto& p : paths) put(ws.dir + "/" + p, "after\n");
  result = run(fb, ws.dir, "bash", {{"command", "pwd"}});
  check(result.text.size() < 6200 && has(result.text, "more"), "stale paths have bounded output");
  // Zero-wait process polling observes changes since the last process snapshot.
  run(fb, ws.dir, "bash", {{"command", ":"}});
  put(ws.dir + "/background.json", "{bad");
  fb.before("process", Value(Object{{"wait_ms", 0}}));
  result = {};
  fb.after("process", Value(Object{{"wait_ms", 0}}), result, nullptr);
  check(has(result.text, "new background.json") && has(result.text, "invalid JSON"), "zero-wait poll covers delayed writes");
}

static void verification_and_ledger() {
  Workspace ws;
  Processes processes;
  ToolContext ctx{ws.dir, nullptr, &processes, nullptr, {}, true};
  Feedback fb(ws.dir);
  Value input(Object{{"command", "printf 'a.cpp:1:2: error: missing\\n'; exit 1"}});
  fb.before("bash", input);
  auto result = run_tool("bash", input, ctx);
  fb.after("bash", input, result, nullptr);
  check(has(result.text, "[serane verification]"), "verification delivered without preview");
  fb.verification(processes.take_verification());
  fb.forget_content();
  check(has(fb.summary(), "missing"), "evidence survives loss of model content");
  Feedback resumed(ws.dir);
  resumed.restore(fb.save());
  check(has(resumed.summary(), "missing") && has(resumed.summary(), "stale"), "restored evidence is explicitly stale");

  FeedbackState state;
  const auto path = ws.dir + "/bad.json";
  put(path, "{");
  state.record({"file:" + path, path, "parse error", "", CheckStatus::Failed, stamp_of(path)});
  state.record({"file:" + path, path, "checker unavailable", "", CheckStatus::Skipped, stamp_of(path)});
  auto summary = state.summary(ws.dir);
  check(has(summary, "Previous unresolved finding") && has(summary, "parse error") && has(summary, "stale"), "skipped check does not clear prior failure");
  state.record({"file:" + path, path, "valid JSON", "", CheckStatus::Passed, stamp_of(path)});
  check(!has(state.summary(ws.dir), "parse error"), "comparable success replaces prior failure");
  for (int i = 0; i < 50; ++i)
    state.record({"command:test" + std::to_string(i), "", std::string(3000, 'x'), "", CheckStatus::Passed});
  check(state.save().size() == 32 && state.summary(ws.dir).size() <= 4000, "ledger and summary bounded");

  FeedbackState dependencies;
  put(ws.dir + "/header.h", "// before\n");
  dependencies.record({"file:" + path, path, "C++ syntax ok", snapshot_revision(take_snapshot(ws.dir)),
                        CheckStatus::Passed, stamp_of(path)});
  put(ws.dir + "/header.h", "// after\n");
  check(has(dependencies.summary(ws.dir), "(stale)"), "workspace-dependent check invalidates on another file changing");

  Feedback classifications(ws.dir);
  classifications.verification({{"build", "located compiler error", 0, true, false},
                                 {"ctest", "No tests were found!!!", 0, false, true}});
  const auto classified = classifications.summary();
  check(has(classified, "build: failed") && has(classified, "ctest: skipped"), "exit zero cannot hide diagnostics or an empty test suite");
}

int main() {
  try {
    Sha256 digest;
    std::string input(129, 'x');
    for (char c : input) digest.update(std::string_view(&c, 1));
    check(digest.finish() == sha256(input) && digest.finish() == sha256(input), "chunked hash and repeat finish");
    versions_and_guard();
    checker_outcomes_and_cache();
    coverage_coalescing_and_bounds();
    verification_and_ledger();
    std::cout << "all feedback tests passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
  }
}
