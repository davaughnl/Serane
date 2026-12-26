// The feedback layer: the write guard, the syntax checks, the notes and the evidence ledger.
#include "feedback.hpp"
#include "digest.hpp"
#include "process.hpp"
#include "file_io.hpp"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace ax;
namespace fs = std::filesystem;
using json::Object;
using json::Value;

namespace {

void check(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}
bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

struct Workspace {
  std::string dir;
  Workspace() {
    char name[] = "/tmp/gx_feedback_XXXXXX";
    dir = fs::canonical(mkdtemp(name));
  }
  ~Workspace() { fs::remove_all(dir); }

  std::string at(const std::string& name) const { return dir + "/" + name; }
  void put(const std::string& name, const std::string& text) const { std::ofstream(at(name)) << text; }
  ToolContext context() const { return ToolContext{dir, nullptr}; }
};

struct PathEnv {
  std::string old = std::getenv("PATH") ? std::getenv("PATH") : "";
  explicit PathEnv(const std::string& path) { setenv("PATH", path.c_str(), 1); }
  ~PathEnv() { setenv("PATH", old.c_str(), 1); }
};

// Runs `change` on a file and then puts its access and modification times back.
template <class Change>
void keeping_mtime(const std::string& path, Change change) {
  struct stat st{};
  stat(path.c_str(), &st);
  change();
#ifdef __APPLE__
  timespec times[] = {st.st_atimespec, st.st_mtimespec};
#else
  timespec times[] = {st.st_atim, st.st_mtim};
#endif
  check(utimensat(AT_FDCWD, path.c_str(), times, 0) == 0, "restore timestamp");
}

// One built-in tool call with the feedback hooks around it.
ToolResult run(Feedback& fb, const Workspace& ws, const std::string& name, Object input, bool notes = true,
               bool deferred = false) {
  const Value value(std::move(input));
  fb.before(name, value, notes);
  auto result = run_tool(name, value, ws.context());
  fb.after(name, value, result, nullptr, notes, deferred);
  return result;
}

void chunked_digest() {
  Sha256 digest;
  const std::string input(129, 'x');
  for (const char& c : input) digest.update(std::string_view(&c, 1));
  check(digest.finish() == sha256(input) && digest.finish() == sha256(input), "chunked hash and repeat finish");
}

// A file read once is protected from being overwritten after someone else changed it.
void write_guard(const Workspace& ws, bool notes) {
  const auto file = ws.at("a.txt");
  ws.put("a.txt", "old\n");
  Feedback fb(ws.dir);
  const auto read = [&] { return run(fb, ws, "read_file", {{"path", "a.txt"}}, notes); };
  check(read().file_digest == sha256("old\n"), "fingerprint matches original bytes");
  const Value write(Object{{"path", "a.txt"}, {"content", "agent\n"}});
  const auto refusal = [&] { return fb.refuse_write("write_file", write); };
  check(refusal().empty(), "fresh read allows replacement");

  const auto before = take_snapshot(ws.dir);
  keeping_mtime(file, [&] {
    // Linux before 6.13 stamps ctime once per clock tick: a rewrite inside the same tick looks unchanged.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    ws.put("a.txt", "new\n");
  });
  check(!diff_snapshots(before, take_snapshot(ws.dir)).empty(), "preserved mtime edit is detected");
  check(!refusal().empty(), "preserved mtime edit is protected");

  read();
  ToolContext ctx = ws.context();
  ctx.before_replace = [&] {
    ws.put("a.txt", "late user work\n");
    return refusal();
  };
  check(run_tool("write_file", write, ctx).is_error, "last moment replacement check refuses a changed file");
  std::string current;
  check(current_text(file, current) && current == "late user work\n", "user bytes survive refused write");
  for (auto& entry : fs::directory_iterator(ws.dir))
    check(!entry.path().filename().string().starts_with(".serane-tmp"), "staged file cleaned up");
}

// Exercises the content check even when metadata is identical to the stored stamp.
void digest_guard(const Workspace& ws) {
  Feedback fb(ws.dir);
  const Value input(Object{{"path", "a.txt"}});
  fb.before("read_file", input);
  auto result = run_tool("read_file", input, ws.context());
  result.file_digest = sha256("different bytes");
  fb.after("read_file", input, result, nullptr);
  check(has(fb.refuse_write("write_file", input), "changed since"), "digest is checked independently of metadata");
}

void versions_and_guard() {
  const Workspace ws;
  for (bool notes : {false, true}) write_guard(ws, notes);
  digest_guard(ws);
}

CheckResult check_file(SyntaxChecks& checks, const Workspace& ws, const std::string& name,
                       const std::atomic<bool>* cancel = nullptr) {
  return checks.run(ws.at(name), ws.dir, cancel);
}

void plain_outcomes(SyntaxChecks& checks, const Workspace& ws) {
  ws.put("a.json", "{broken");
  check(check_file(checks, ws, "a.json").status == CheckStatus::Failed, "invalid JSON fails");
  check(check_file(checks, ws, "a.ts").status == CheckStatus::Skipped, "unsupported language is explicit");
  check(has(check_file(checks, ws, "a.cpp").note, "no compile_commands"), "missing build flags are explicit");
  const std::atomic<bool> cancelled{true};
  check(check_file(checks, ws, "a.json", &cancelled).status == CheckStatus::Cancelled, "cancelled check");
}

// A stand-in python3, alone on PATH, plays a checker that is missing, slow or edits the file.
void interpreter_outcomes(SyntaxChecks& checks, const Workspace& ws) {
  fs::create_directory(ws.at("bin"));
  const PathEnv env(ws.at("bin"));
  ws.put("a.py", "x = 1\n");
  check(check_file(checks, ws, "a.py").status == CheckStatus::Skipped, "missing interpreter");
  ws.put("bin/python3", "#!/bin/sh\nexec /bin/sleep 2\n");
  fs::permissions(ws.at("bin/python3"), fs::perms::owner_all);
  check(checks.run(ws.at("a.py"), ws.dir, nullptr, 25).status == CheckStatus::TimedOut, "checker timeout");
  ws.put("bin/python3", "#!/bin/sh\nprintf 'x=2\\n' > '" + ws.at("a.py") + "'\n");
  check(check_file(checks, ws, "a.py").status == CheckStatus::Stale, "changed during check is stale");
}

void compile_database_cache(SyntaxChecks& checks, const Workspace& ws) {
  ws.put("a.cpp", "static_assert(MARK == 2);\n");
  const auto database = [&](int mark) {
    const json::Array args{"c++", "-std=c++20", "-DMARK=" + std::to_string(mark), "a.cpp"};
    const Value entry(Object{{"directory", ws.dir}, {"file", "a.cpp"}, {"arguments", Value(args)}});
    ws.put("compile_commands.json", Value(json::Array{entry}).dump());
  };
  database(1);
  check(check_file(checks, ws, "a.cpp").status == CheckStatus::Failed, "first compile database flags");
  keeping_mtime(ws.at("compile_commands.json"), [&] { database(2); });
  check(check_file(checks, ws, "a.cpp").status == CheckStatus::Passed,
        "compile cache invalidates on same-size changed flags");
}

void checker_outcomes_and_cache() {
  const Workspace ws;
  SyntaxChecks checks;
  plain_outcomes(checks, ws);
  interpreter_outcomes(checks, ws);
  compile_database_cache(checks, ws);
}

void coalesced_checks(Feedback& fb, const Workspace& ws) {
  const auto write = [&](const char* content) {
    run(fb, ws, "write_file", {{"path", "a.json"}, {"content", content}}, true, true);
  };
  const auto flushed = [&](const char* content) {
    write(content);
    return fb.flush(nullptr);
  };
  write("{");
  const auto note = flushed("{}");
  check(fb.metrics().checks == 1 && !has(note, "[serane check]"), "same-file checks coalesce to final content, which passes quietly");
  check(has(flushed("{"), "invalid JSON"), "a failing check is shown");
  check(has(flushed("{}"), "valid JSON"), "the check that clears a failure is shown");
  check(!has(flushed("[]"), "[serane check]"), "later passes are quiet again");
}

// Generic mutation observation is also used for direct MCP calls.
void mcp_mutation(Feedback& fb, const Workspace& ws) {
  const Value input(Object{});
  fb.before("mcp__test__write", input, true, false, true);
  ws.put("mcp.json", "{bad");
  ToolResult result{"ok", false};
  fb.after("mcp__test__write", input, result, nullptr);
  check(has(result.text, "new mcp.json") && has(result.text, "invalid JSON"), "MCP mutation reports and checks files");
}

void many_stale_reads(Feedback& fb, const Workspace& ws) {
  std::vector<std::string> paths;
  for (int i = 0; i < 80; ++i) {
    const auto path = "read" + std::to_string(i) + std::string(90, 'x') + ".txt";
    ws.put(path, "before\n");
    run(fb, ws, "read_file", {{"path", path}});
    paths.push_back(path);
  }
  for (const auto& p : paths) ws.put(p, "after\n");
  const auto result = run(fb, ws, "bash", {{"command", "pwd"}});
  check(result.text.size() < 6200 && has(result.text, "more"), "stale paths have bounded output");
}

// Zero-wait process polling observes changes since the last process snapshot.
void delayed_writes(Feedback& fb, const Workspace& ws) {
  run(fb, ws, "bash", {{"command", ":"}});
  ws.put("background.json", "{bad");
  const Value poll(Object{{"wait_ms", 0}});
  fb.before("process", poll);
  ToolResult result;
  fb.after("process", poll, result, nullptr);
  check(has(result.text, "new background.json") && has(result.text, "invalid JSON"), "zero-wait poll covers delayed writes");
}

// One Feedback throughout: the later steps run with what the earlier ones left in it.
void coverage_coalescing_and_bounds() {
  const Workspace ws;
  Feedback fb(ws.dir);
  fb.begin_batch();
  coalesced_checks(fb, ws);
  mcp_mutation(fb, ws);
  many_stale_reads(fb, ws);
  delayed_writes(fb, ws);
}

void evidence_survives() {
  const Workspace ws;
  Processes processes;
  const ToolContext ctx{ws.dir, nullptr, &processes, nullptr, {}, true};
  Feedback fb(ws.dir);
  const Value input(Object{{"command", "printf 'a.cpp:1:2: error: missing\\n'; exit 1"}});
  fb.before("bash", input);
  auto result = run_tool("bash", input, ctx);
  fb.after("bash", input, result, nullptr);
  check(has(result.text, "[serane verification]"), "verification delivered without preview");
  fb.verification(processes.take_verification());
  fb.forget_content();
  check(has(fb.summary(), "missing"), "evidence survives loss of model content");
  Feedback resumed(ws.dir);
  resumed.restore(fb.save());
  const auto restored = resumed.summary();
  check(has(restored, "missing") && has(restored, "stale"), "restored evidence is explicitly stale");
}

void ledger_rules() {
  const Workspace ws;
  FeedbackState state;
  const auto path = ws.at("bad.json");
  ws.put("bad.json", "{");
  const auto record = [&](const char* text, CheckStatus status) {
    state.record({"file:" + path, path, text, "", status, stamp_of(path)});
  };
  record("parse error", CheckStatus::Failed);
  record("checker unavailable", CheckStatus::Skipped);
  const auto summary = state.summary(ws.dir);
  check(has(summary, "Previous unresolved finding") && has(summary, "parse error") && has(summary, "stale"),
        "skipped check does not clear prior failure");
  record("valid JSON", CheckStatus::Passed);
  check(!has(state.summary(ws.dir), "parse error"), "comparable success replaces prior failure");
  for (int i = 0; i < 50; ++i)
    state.record({"command:test" + std::to_string(i), "", std::string(3000, 'x'), "", CheckStatus::Passed});
  check(state.save().size() == 32 && state.summary(ws.dir).size() <= 4000, "ledger and summary bounded");

  FeedbackState dependencies;
  ws.put("header.h", "// before\n");
  dependencies.record({"file:" + path, path, "C++ syntax ok", snapshot_revision(take_snapshot(ws.dir)),
                       CheckStatus::Passed, stamp_of(path)});
  ws.put("header.h", "// after\n");
  check(has(dependencies.summary(ws.dir), "(stale)"), "workspace-dependent check invalidates on another file changing");

  Feedback classifications(ws.dir);
  classifications.verification(
      {{"build", "located compiler error", 0, true, false}, {"ctest", "No tests were found!!!", 0, false, true}});
  const auto classified = classifications.summary();
  check(has(classified, "build: failed") && has(classified, "ctest: skipped"),
        "exit zero cannot hide diagnostics or an empty test suite");
}

}  // namespace

int main() {
  try {
    for (auto* test : {chunked_digest, versions_and_guard, checker_outcomes_and_cache, coverage_coalescing_and_bounds,
                       evidence_survives, ledger_rules})
      test();
    std::cout << "all feedback tests passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
  }
}
