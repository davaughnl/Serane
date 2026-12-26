// apply_patch: parsing Codex's patch format, finding lines as Codex does, applying all files or none,
// and how approvals, team scopes, the read ledger and requests treat it.
#include <stdlib.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "approvals.hpp"
#include "feedback.hpp"
#include "patch.hpp"
#include "responses.hpp"
#include "task_group.hpp"
#include "tools.hpp"
#include "workspace.hpp"

using namespace ax;
namespace fs = std::filesystem;

namespace {
int failures = 0;

void expect(bool ok, const std::string& what) {
  if (!ok) std::fprintf(stderr, "FAIL: %s\n", what.c_str()), ++failures;
}

bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

std::string temp_dir() {
  char tmpl[] = "/tmp/serane-patch-XXXXXX";
  const char* dir = mkdtemp(tmpl);
  return fs::canonical(dir ? dir : "/tmp").string();
}

void write(const std::string& path, const std::string& text) {
  fs::create_directories(fs::path(path).parent_path());
  std::ofstream(path, std::ios::binary) << text;
}

std::string slurp(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// The text of a patch made of these file sections.
std::string wrap(const std::string& body) { return "*** Begin Patch\n" + body + "*** End Patch"; }

// The input of an apply_patch call: with the given text as it is, or with these file sections.
json::Value raw(const std::string& text) { return json::Value(json::Object{{"patch", text}}); }
json::Value patch(const std::string& body) { return raw(wrap(body)); }

std::string applied(const std::string& original, const std::string& body, std::string* error = nullptr) {
  std::vector<PatchFile> files;
  std::string err, out;
  if (!parse_patch(wrap("*** Update File: f\n" + body), files, err)) {
    if (error) *error = err;
    return "<parse error>";
  }
  if (!apply_chunks(original, files[0].chunks, "f", out, err)) {
    if (error) *error = err;
    return "<not applied>";
  }
  return out;
}

void parsing() {
  std::vector<PatchFile> files;
  std::string error;
  expect(parse_patch("*** Begin Patch\n*** Add File: a/new.txt\n+one\n+two\n*** Delete File: gone.txt\n"
                     "*** Update File: old.py\n*** Move to: new.py\n@@ def f():\n-    pass\n+    return 1\n*** End Patch\n",
                     files, error),
         "a patch with every kind of file parses: " + error);
  expect(files.size() == 3 && files[0].kind == PatchFile::Kind::Add && files[0].content == "one\ntwo\n" &&
             files[1].kind == PatchFile::Kind::Delete && files[1].path == "gone.txt" &&
             files[2].move_to == "new.py" && files[2].chunks.size() == 1 && files[2].chunks[0].context == "def f():",
         "the files parse as written");
  expect(parse_patch("<<'EOF'\n*** Begin Patch\n*** Delete File: x\n*** End Patch\nEOF", files, error) && files.size() == 1,
         "a heredoc around the patch is allowed");
  struct Refused {
    std::string text, reason, what;
  };
  const Refused refused[] = {
      {"*** Update File: x\n-a\n+b\n", "*** Begin Patch", "the begin marker is required"},
      {"*** Begin Patch\n*** Update File: x\n-a\n+b\n", "*** End Patch", "the end marker is required"},
      {wrap("*** Update File: x\n"), "changes nothing", "an update without changes is refused"},
      {wrap("*** Update File: x\n-a\nb\n"), "line 4", "a line without a prefix is refused, with its number"},
      {wrap("hello\n"), "expected", "text between files is refused"},
  };
  for (const Refused& r : refused)
    expect(!parse_patch(r.text, files, error) && has(error, r.reason), r.what + ": " + error);
  expect(patch_paths(patch("*** Update File: a\n*** Move to: b\n-x\n+y\n*** Add File: c\n+z\n")) ==
             std::vector<std::string>({"a", "b", "c"}),
         "patch_paths lists move targets too");
  expect(patch_paths(raw("nonsense")).empty(), "a patch that doesn't parse names no files");
  expect(patch_text(json::Value(json::Object{{"input", "x"}})) == "x", "Codex's input name works too");
  expect(parse_patch("*** Begin Patch\n*** Add File: a\n+one\n\n+three\n\n*** Add File: b\n+x\n*** End Patch", files, error) &&
             files.size() == 2 && files[0].content == "one\n\nthree\n",
         "an unmarked blank line inside an added file is part of it, a trailing one isn't: " + error);
  expect(parse_patch("*** Begin Patch\n*** Update File: f\n@@ -3,2 +3,2 @@ fn\n-a\n+b\n*** End Patch", files, error) &&
             files[0].chunks[0].context.empty(),
         "a unified diff's @@ line numbers aren't taken for a line to find");
}

void matching() {
  expect(applied("a\nb\r\nc\n", "@@\n-a\n+A\n") == "A\nb\r\nc\n", "each line keeps its own ending");
  expect(applied("a\nb\r\nc\n", "@@\n-b\n+B\n+B2\n") == "a\nB\r\nB2\r\nc\n", "new lines end like the one replaced");
  expect(applied("a\r\nb", "@@\n b\n+c\n") == "a\r\nb\r\nc", "a CRLF file without a last newline stays one");
  const std::string file = "a\nb\nc\nb\nd\n", second = "a\nb\nc\nB\nd\n", first = "a\nB\nc\nb\nd\n";
  struct Applies {
    std::string original, body, result, what;
  };
  const Applies applies[] = {
      {file, "@@\n a\n-b\n+B\n", first, "a change replaces the first match"},
      {file, "@@ c\n-b\n+B\n", second, "an @@ line picks the later match"},
      {file, "@@\n-b\n+B\n@@\n-b\n+X\n", "a\nB\nc\nX\nd\n", "sections apply in order"},
      {file, "@@ c\n c\n-b\n+B\n", second, "the @@ line may be repeated as an unchanged line"},
      {file, "@@ -1,2 +1,2 @@\n a\n-b\n+B\n", first, "unified diff headers work"},
      {file, "@@ c\n+new\n", "a\nb\nc\nnew\nb\nd\n", "additions only go after the @@ line"},
      {file, "@@\n+end\n", file + "end\n", "additions only without @@ go at the end"},
      {"x\nb\nb\n", "@@\n-b\n+B\n*** End of File\n", "x\nb\nB\n", "End of File matches at the end"},
      {"  keep();  \nold();\n", "@@\n keep();\n-old();\n+new();\n", "  keep();  \nnew();\n",
       "unchanged lines that match loosely stay as the file has them"},
      {"say(“hi”) — ok\n", "@@\n-say(\"hi\") - ok\n+done\n", "done\n",
       "typographic quotes and dashes match their ASCII forms"},
      {"a\r\nb\r\n", "@@\n-a\n+A\n", "A\r\nb\r\n", "\\r\\n line endings are kept"},
      {"a\nb", "@@\n-b\n+B\n", "a\nB", "a file without a last newline stays without"},
  };
  for (const Applies& c : applies) expect(applied(c.original, c.body) == c.result, c.what);

  std::string error;
  expect(applied(file, "@@\n-zzz\n+y\n", &error) == "<not applied>" && has(error, "zzz") && has(error, "No file was changed"),
         "lines that aren't there are reported: " + error);
  expect(applied(file, "@@ nowhere\n-a\n+b\n", &error) == "<not applied>" && has(error, "nowhere"),
         "an @@ line that isn't there is reported");
}

void applying() {
  {  // Move to keeps the permissions, and a move that can't remove the old file changes nothing.
    const std::string dir = temp_dir();
    const ToolContext ctx{dir, nullptr};
    write(dir + "/run.sh", "echo hi\n");
    fs::permissions(dir + "/run.sh", fs::perms::owner_all);
    ToolResult r = apply_patch(patch("*** Update File: run.sh\n*** Move to: tool.sh\n"), ctx);
    expect(!r.is_error && fs::status(dir + "/tool.sh").permissions() == fs::perms::owner_all, "a moved script stays executable");
    if (geteuid() != 0) {
      write(dir + "/ro/f", "x\n");
      fs::permissions(dir + "/ro", fs::perms::owner_read | fs::perms::owner_exec);
      r = apply_patch(patch("*** Update File: ro/f\n*** Move to: moved\n"), ctx);
      expect(r.is_error && fs::exists(dir + "/ro/f") && !fs::exists(dir + "/moved") && r.changes.empty(),
             "a move that can't delete the old file fails: " + r.text);
      fs::permissions(dir + "/ro", fs::perms::owner_all);
    }
    fs::remove_all(dir);
  }
  const std::string dir = temp_dir();
  const ToolContext ctx{dir, nullptr};
  write(dir + "/src/a.ts", "export const a = 1;\nexport const b = 2;\n");
  write(dir + "/old.txt", "bye\n");
  write(dir + "/move.txt", "one\ntwo\n");
  const auto run = [&](const std::string& body) { return run_tool("apply_patch", patch(body), ctx); };
  ToolResult r = run("*** Add File: sdk/new.ts\n+export {};\n*** Update File: src/a.ts\n@@\n"
                     " export const a = 1;\n-export const b = 2;\n+export const b = 3;\n*** Delete File: old.txt\n"
                     "*** Update File: move.txt\n*** Move to: moved/now.txt\n@@\n one\n-two\n+2\n");
  expect(!r.is_error, "a patch over four files applies: " + r.text);
  expect(slurp(dir + "/sdk/new.ts") == "export {};\n", "the new file is there, with its folder");
  expect(slurp(dir + "/src/a.ts") == "export const a = 1;\nexport const b = 3;\n", "the update is made");
  expect(!fs::exists(dir + "/old.txt"), "the deleted file is gone");
  expect(!fs::exists(dir + "/move.txt") && slurp(dir + "/moved/now.txt") == "one\n2\n", "the moved file moved, changed");
  expect(r.changes.size() == 5 && has(r.text, "A sdk/new.ts") && has(r.text, "D old.txt") && has(r.text, "-> moved/now.txt"),
         "every change is reported: " + r.text);

  // All or nothing: the second file fails, so the first isn't written either.
  r = run("*** Update File: src/a.ts\n@@\n-export const a = 1;\n+export const a = 9;\n"
          "*** Update File: src/a.ts\n@@\n-nothing\n+x\n");
  expect(r.is_error && has(r.text, "twice"), "a file named twice is refused");
  r = run("*** Add File: first.txt\n+x\n*** Update File: src/a.ts\n@@\n-missing\n+x\n");
  expect(r.is_error && !fs::exists(dir + "/first.txt") && r.changes.empty(), "nothing is written unless every change applies");
  r = run("*** Delete File: nope.txt\n");
  expect(r.is_error && has(r.text, "nope.txt"), "deleting a missing file fails");
  r = run("*** Update File: src/a.ts\n*** Move to: sdk/new.ts\n@@\n-export const a = 1;\n+x\n");
  expect(r.is_error && has(r.text, "already exists") && fs::exists(dir + "/src/a.ts"), "a move never replaces a file");
  // Two names for one file: on a case-insensitive disk, or through a link.
  fs::create_symlink(dir + "/src/a.ts", dir + "/alias.ts");
  r = run("*** Update File: src/a.ts\n@@\n-export const a = 1;\n+x\n"
          "*** Update File: alias.ts\n@@\n-export const b = 3;\n+y\n");
  expect(r.is_error && has(r.text, "same file") && slurp(dir + "/src/a.ts").find("x\n") == std::string::npos,
         "the same file under two names is refused before anything is written: " + r.text);
  r = run_tool("apply_patch", json::Value(json::Object{}), ctx);
  expect(r.is_error && has(r.text, "patch"), "the patch is required");
}

void ledger() {
  const std::string dir = temp_dir();
  write(dir + "/kept.txt", "something the model hasn't read\n");
  Feedback fb(dir);
  const json::Value add = patch("*** Add File: kept.txt\n+replaced\n");
  expect(has(fb.refuse_write("apply_patch", add), "Not written") && has(fb.refuse_write("apply_patch", add), "Update File"),
         "adding over a file the model hasn't read is refused");
  expect(fb.refuse_write("apply_patch", patch("*** Add File: fresh.txt\n+x\n")).empty(),
         "adding a new file is fine");

  // What a patch adds, the model has seen whole: write_file may replace it next.
  const json::Value made = patch("*** Add File: made.txt\n+mine\n");
  const ToolContext ctx{dir, nullptr};
  fb.before("apply_patch", made, true, false, true, nullptr);
  ToolResult r = run_tool("apply_patch", made, ctx);
  fb.after("apply_patch", made, r, nullptr, true, false);
  expect(!r.is_error, "the add applies");
  const json::Value rewrite(json::Object{{"path", "made.txt"}, {"content", "again\n"}});
  expect(fb.refuse_write("write_file", rewrite).empty(), "a file the patch added counts as read");
}

void policies() {
  const std::string dir = temp_dir();
  const AutoPolicy autop = auto_policy(ApprovalMode::Auto);
  const json::Value inside = patch("*** Add File: a.txt\n+x\n*** Add File: src/b.txt\n+y\n");
  const json::Value outside = patch("*** Add File: a.txt\n+x\n*** Add File: /etc/serane-x\n+y\n");
  expect(!tool_needs_approval("apply_patch", inside, dir, "", autop), "auto: a patch of ordinary files runs");
  expect(tool_needs_approval("apply_patch", outside, dir, "", autop), "auto: one file outside the folder asks");
  expect(tool_needs_approval("apply_patch", inside, dir, "", auto_policy(ApprovalMode::Ask)), "ask: patches ask");
  expect(!tool_needs_approval("apply_patch", raw("not a patch"), dir, "", auto_policy(ApprovalMode::Ask)),
         "a patch that can't change anything doesn't ask");
  expect(always_key("apply_patch", inside, dir) == "apply_patch" && always_key("apply_patch", outside, dir).empty(),
         "always-allow covers only ordinary files");
  expect(tool_paths(ToolContext{dir, nullptr}, "apply_patch", inside) ==
             std::vector<std::string>({dir + "/a.txt", dir + "/src/b.txt"}),
         "tool_paths makes every path absolute");
  write(dir + "/src/c.txt", "one\n");
  const auto details = approval_details("apply_patch", patch("*** Update File: src/c.txt\n-one\n+two\n"), dir);
  bool removed = false, added = false;
  for (const DiffLine& l : details) removed |= l.kind == '-' && l.text == "one", added |= l.kind == '+' && l.text == "two";
  expect(removed && added, "approvals show each file's diff");

  ToolPolicy scope;
  scope.task = "t";
  scope.tools = {"apply_patch"};
  scope.files = {dir + "/src"};
  expect(scope.refuse("apply_patch", patch("*** Add File: src/x\n+1\n"), dir).empty(),
         "a task may patch its own files");
  expect(has(scope.refuse("apply_patch", inside, dir), "only change the files"), "one file out of scope refuses all");
  expect(has(scope.refuse("apply_patch", raw("garbage"), dir), "only change the files"), "a patch with no files is refused");
}

void requests_and_folders() {
  ResponsesRequest req;
  req.model = "gpt-6.3-astra";
  req.effort = "medium";
  json::Value tools = tool_definitions();
  json::Value body = responses_body(req, "", tools);
  expect(body["parallel_tool_calls"].as_bool(false), "responses ask for parallel tool calls");
  req.summarize = true;
  expect(!responses_body(req, "", tools).find("parallel_tool_calls"), "summaries don't");
  bool offered = false;
  for (const json::Value& t : tools.items()) offered |= t["name"].as_str() == "apply_patch";
  expect(offered, "apply_patch is offered");

  expect(in_dependency_dir("sdk/node_modules/typescript/lib/lib.d.ts") && in_dependency_dir("/x/.venv/lib/a.py"),
         "installed packages are dependencies");
  expect(!in_dependency_dir("src/node_modules.ts") && !in_dependency_dir("src/app.ts"), "the project's own files aren't");
}

}  // namespace

// read_file's "<number>\t" copied into the patch, as gpt-oss does.
void numbered() {
  const std::string file = "alpha\nThe sky is blue.\nomega\n";
  expect(applied(file, "@@\n-2\tThe sky is blue.\n+2\tThe sky is green.\n") == "alpha\nThe sky is green.\nomega\n",
         "numbered lines match by their numbers");
  expect(applied(file, "@@\n 1\talpha\n-2\tThe sky is blue.\n+The sky is green.\n") == "alpha\nThe sky is green.\nomega\n",
         "with context, and an added line without one");
  expect(applied(file, "@@\n-7\tThe sky is blue.\n+x\n") == "<not applied>", "a wrong number is not guessed at");
  expect(applied("1\ta\n2\tb\n", "@@\n-2\tb\n+2\tc\n") == "1\ta\n2\tc\n", "a file that really has them is left as it is");
}

int main() {
  numbered();
  parsing();
  matching();
  applying();
  ledger();
  policies();
  requests_and_folders();
  if (failures) {
    std::fprintf(stderr, "%d patch test(s) failed\n", failures);
    return 1;
  }
  std::printf("patch tests passed\n");
  return 0;
}
