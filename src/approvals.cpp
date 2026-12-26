#include "approvals.hpp"

#include "danger.hpp"
#include "file_io.hpp"
#include "patch.hpp"
#include "path_policy.hpp"
#include "shell_policy.hpp"
#include "tools.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <set>

namespace fs = std::filesystem;

namespace ax {

using json::Value;

const std::vector<ApprovalModeInfo>& approval_modes() {
  static const std::vector<ApprovalModeInfo> modes = {
      {ApprovalMode::Auto, "auto", "edit, build, test and read freely; ask for the rest"},
      {ApprovalMode::Ask, "ask", "ask before anything but reading this folder"},
      {ApprovalMode::Read, "read", "read freely; ask before any change"},
      {ApprovalMode::Sudo, "sudo", "never ask"},
  };
  return modes;
}

std::string approval_mode_name(ApprovalMode mode) {
  for (const ApprovalModeInfo& m : approval_modes())
    if (m.mode == mode) return m.name;
  return approval_modes().front().name;
}

std::string approval_mode_names() {
  std::string out;
  const auto& modes = approval_modes();
  for (size_t i = 0; i < modes.size(); ++i) {
    if (i) out += i + 1 == modes.size() ? " or " : ", ";
    out += modes[i].name;
  }
  return out;
}

bool parse_approval_mode(const std::string& name, ApprovalMode& out) {
  for (const ApprovalModeInfo& m : approval_modes())
    if (name == m.name) return out = m.mode, true;
  return false;
}

ApprovalMode default_approval_mode() {
  ApprovalMode mode = approval_modes().front().mode;
  if (const char* env = std::getenv("SERANE_APPROVALS")) parse_approval_mode(env, mode);
  return mode;
}

AutoPolicy auto_policy(ApprovalMode mode) {
  switch (mode) {
    case ApprovalMode::Ask: return {};
    case ApprovalMode::Read: return {.outside = true};
    case ApprovalMode::Auto:
    case ApprovalMode::Sudo: return {true, true, true};
  }
  return {};
}

namespace {

// The first word after the program that isn't an option.
const std::string* subcommand(const std::vector<std::string>& w) {
  for (size_t i = 1; i < w.size(); ++i)
    if (!w[i].empty() && w[i][0] != '-') return &w[i];
  return nullptr;
}

bool has_word(const std::vector<std::string>& w, std::initializer_list<const char*> any) {
  for (size_t i = 1; i < w.size(); ++i)
    for (const char* a : any)
      if (w[i] == a || w[i].rfind(std::string(a) + "=", 0) == 0) return true;
  return false;
}

bool script_file(const std::string& word, std::initializer_list<const char*> exts) {
  return !word.empty() && word[0] != '-' &&
         std::any_of(exts.begin(), exts.end(), [&](std::string_view e) { return word.size() > e.size() && word.ends_with(e); });
}

}  // namespace

namespace {

using Words = std::vector<std::string>;

// Subcommands that build, check or run the workspace. Not install, publish or anything that downloads, since those
// reach outside it.
bool builds(const Words& w) {
  static const std::map<std::string, std::set<std::string>> tools = {
      {"cargo", {"build", "b", "check", "c", "test", "t", "clippy", "fmt", "run", "r", "bench", "doc", "tree", "metadata"}},
      {"go", {"build", "test", "vet", "run", "fmt", "list"}},
      {"swift", {"build", "test", "run"}},
      {"npm", {"test", "t", "run", "run-script", "build", "lint"}},
      {"pnpm", {"test", "t", "run", "build", "lint", "typecheck"}},
      {"yarn", {"test", "run", "build", "lint", "typecheck"}},
      {"bun", {"test", "run"}},
      {"zig", {"build", "test", "fmt", "ast-check"}},
      {"deno", {"test", "check", "fmt", "lint"}},
      {"dotnet", {"build", "test", "run", "format"}},
      {"gradle", {"build", "test", "check", "assemble"}},
      {"mvn", {"compile", "test", "verify", "package"}},
  };
  const auto tool = tools.find(w[0]);
  if (tool == tools.end()) return false;
  const std::string* sub = subcommand(w);
  return sub && tool->second.count(*sub) > 0;
}

// Making empty folders and files: no options, except mkdir -p.
bool makes_entries(const Words& w) {
  return w.size() > 1 && std::all_of(w.begin() + 1, w.end(), [&](const std::string& a) {
    return a.empty() || a[0] != '-' || (w[0] == "mkdir" && a == "-p");
  });
}

bool runs_python(const Words& w) {
  static const std::set<std::string> modules = {"pytest", "unittest", "py_compile", "compileall", "mypy"};
  if (w.size() > 2 && w[1] == "-m") return modules.count(w[2]) > 0;
  return w.size() > 1 && script_file(w[1], {".py"});  // not -c: that's code, not the workspace's
}

bool runs_node(const Words& w) { return w.size() > 1 && (w[1] == "--test" || script_file(w[1], {".js", ".mjs", ".cjs"})); }

// -E and -P run anything, and --install writes outside.
bool runs_cmake(const Words& w) { return !has_word(w, {"-E", "-P", "--install"}); }

bool always(const Words&) { return true; }

}  // namespace

bool dev_command(const std::vector<std::string>& w) {
  if (w.empty() || w[0].empty()) return false;
  const std::string& prog = w[0];
  // A program in the workspace, such as ./build/tests. Never one found through PATH by a path.
  if (prog.starts_with("./")) return prog.size() > 2 && prog.find("/../") == std::string::npos;
  if (prog.find('/') != std::string::npos) return false;

  static const std::map<std::string, bool (*)(const Words&)> programs = {
      {"make", always}, {"gmake", always}, {"ninja", always}, {"ctest", always}, {"pytest", always}, {"py.test", always},
      {"tsc", always}, {"cc", always}, {"c++", always}, {"gcc", always}, {"g++", always}, {"clang", always},
      {"clang++", always}, {"rustc", always}, {"javac", always}, {"cmake", runs_cmake}, {"mkdir", makes_entries},
      {"touch", makes_entries}, {"python", runs_python}, {"python3", runs_python}, {"node", runs_node},
  };
  const auto found = programs.find(prog);
  return found != programs.end() ? found->second(w) : builds(w);
}

namespace {

// The gx app puts all of its tools behind this one, which can do anything from reading a page to running commands.
bool is_gx_wrapper(const std::string& name) {
  constexpr std::string_view end = "__gx_use_tool";
  return name.starts_with("mcp__") && name.size() > end.size() && name.ends_with(end);
}

// The ordinary ways to use a page, which "always" covers together.
bool browser_control(const std::string& tool) {
  return tool == "browser_open" || tool == "browser_navigate" || tool == "browser_click" || tool == "browser_type" ||
         tool == "browser_press";
}

// `text` line by line, the first marked with `mark`. `end` past the size keeps a final empty line.
void add_lines(std::vector<DiffLine>& out, const std::string& text, const char* mark, size_t end) {
  for (size_t pos = 0, nl = 0; pos < end; pos = nl + 1) {
    nl = std::min(text.find('\n', pos), text.size());
    out.push_back({' ', (pos == 0 ? mark : "  ") + text.substr(pos, nl - pos)});
  }
}

}  // namespace

std::string gx_tool(const std::string& name, const Value& input) {
  if (!is_gx_wrapper(name)) return "";
  const Value* found = nullptr;
  for (const auto& [key, value] : input.members()) {
    if (key != "name") continue;
    if (found) return "";  // we would use the first and the app the last
    found = &value;
  }
  if (!found || !found->is_string()) return "";
  const std::string& tool = found->as_str();
  const bool plain = tool.size() <= 64 && tool.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos;
  return plain ? tool : "";
}

bool gx_tool_only_reads(const std::string& name, const Value& input) {
  if (name == "mcp__gx-browser__gx_search_tools") return true;
  if (name != "mcp__gx-browser__gx_use_tool") return false;
  // Not terminal_read: the user's own terminal can show anything. Not browser_eval: it runs code.
  static const std::set<std::string> reads = {"browser_read", "browser_find", "browser_console", "browser_network",
                                              "browser_screenshot", "terminal_list"};
  return reads.count(gx_tool(name, input)) > 0;
}

namespace {
// Whether every file a file tool's call names is an ordinary one in this folder. A patch that doesn't
// parse names none and changes nothing.
bool ordinary_writes(const std::string& name, const Value& input, const std::string& cwd) {
  const auto paths = tool_paths(ToolContext{cwd, nullptr}, name, input);
  if (paths.empty()) return name == "apply_patch";
  return std::all_of(paths.begin(), paths.end(), [&](const std::string& p) { return ordinary_write(p, cwd); });
}

// Anything but an explicit no, so a value of the wrong type can't skip an approval.
bool wants_terminal(const Value& input) {
  const Value* v = input.find("tty");
  return v && !v->is_null() && !(v->is_bool() && !v->as_bool());
}
}  // namespace

namespace {

// Typing can run anything; checking on or stopping our own processes can't.
bool types_into_process(const Value& input) {
  const Value* v = input.find("input");
  return v && !v->is_null() && !(v->is_string() && v->as_str().empty());
}

// Undo can put back what an ordinary write changes.
bool write_needs_approval(const std::string& name, const Value& input, const std::string& cwd, const AutoPolicy& policy) {
  // A patch that doesn't parse can't change anything: running it only returns the error.
  if (name == "apply_patch" && patch_paths(input).empty()) return false;
  return !policy.edits || !ordinary_writes(name, input, cwd);
}

// Of the other tools only read_file runs without asking, and not on a sensitive file.
bool other_needs_approval(const std::string& name, const Value& input, const std::string& cwd,
                          const std::string& log_dir, const AutoPolicy& policy) {
  const std::string path = tool_path(ToolContext{cwd, nullptr}, name, input);
  if (name != "read_file") return true;
  return !path.empty() && sensitive_path(path, cwd, true, log_dir, true, policy.outside);
}

}  // namespace

bool tool_needs_approval(const std::string& name, const Value& input, const std::string& cwd,
                         const std::string& log_dir, const AutoPolicy& policy) {
  if (name == "search") return false;
  if (name == "bash") return wants_terminal(input) || !can_auto_run(input["command"].as_str(), cwd, log_dir, policy);
  if (name == "process") return types_into_process(input);
  if (is_file_write_tool(name)) return write_needs_approval(name, input, cwd, policy);
  return other_needs_approval(name, input, cwd, log_dir, policy);
}

namespace {

// What "always" would remember for a call, and how that is put to the user. No key: it can't be remembered.
struct Remembered {
  std::string key, label;
};

Remembered remembered_gx(const std::string& name, const Value& input) {
  const std::string tool = gx_tool(name, input);
  if (tool.empty() || tool == "terminal_write") return {};  // typing is never remembered
  if (browser_control(tool)) return {name + ":browser", "opening pages, clicking and typing in the gx browser"};
  if (tool.starts_with("browser_") || tool.starts_with("desktop_") || tool == "terminal_read")
    return {name + ":" + tool, "all " + tool + " calls"};
  return {name + "=" + input.dump(), "this exact " + tool + " call"};  // terminal_run, run_app and the like run commands
}

Remembered remembered(const std::string& name, const Value& input, const std::string& cwd) {
  if (is_file_write_tool(name)) {
    if (!ordinary_writes(name, input, cwd)) return {};
    return {name, name + " on ordinary files in this folder"};
  }
  if (name == "read_file") return {"read_file=" + input["path"].as_str(), "reading this file"};  // only sensitive paths ask
  if (name == "browser" || name == "computer") return {};  // never remember permission across UI states
  if (name == "process" || (name == "bash" && wants_terminal(input))) return {};  // typing is never remembered
  if (is_gx_wrapper(name)) return remembered_gx(name, input);
  if (name != "bash") return {name, "all " + name + " calls"};
  const std::string key = bash_always_key(input["command"].as_str());
  if (key.empty()) return {};
  return {key, key.starts_with("bash:") ? "`" + key.substr(5) + " …` commands" : "this exact command"};
}

}  // namespace

std::string always_key(const std::string& name, const json::Value& input, const std::string& cwd) {
  return remembered(name, input, cwd).key;
}

std::string always_label(const std::string& name, const json::Value& input, const std::string& cwd) {
  return remembered(name, input, cwd).label;
}

bool always_covers(const std::string& key, const std::string& name, const json::Value& input, const std::string& cwd) {
  return !key.empty() && key == always_key(name, input, cwd);
}

namespace {

std::vector<DiffLine> command_details(const Value& input) {
  std::vector<DiffLine> out;
  const std::string& command = input["command"].as_str();
  add_lines(out, command, "$ ", command.size() + 1);
  if (wants_terminal(input)) out.push_back({'~', "(runs in a terminal; anything typed into it is approved separately)"});
  if (const std::string why = dangerous_reason(command); !why.empty()) out.push_back({'~', "(asks every time: it " + why + ")"});
  return out;
}

std::vector<DiffLine> typed_details(const std::string& text) {
  std::vector<DiffLine> out;
  add_lines(out, text, "> ", text.size());
  if (!text.empty() && text.back() != '\n' && text.back() != '\r') out.push_back({'~', "(without pressing Enter)"});
  return out;
}

// What an edit or a write would change in `path`.
void add_change(std::vector<DiffLine>& out, const std::string& name, const Value& input, const std::string& path) {
  std::string before, after;
  if (name == "edit_file") {
    if (input["replace_all"].as_bool(false)) out.push_back({'~', "(replaces every occurrence)"});
    before = input["old_string"].as_str();
    after = input["new_string"].as_str();
  } else {
    if (!current_text(path, before)) {
      before.clear();
      std::error_code ec;
      out.push_back({'~', fs::exists(path, ec) ? "(replaces a file that can't be shown)" : "(new file)"});
    }
    after = input["content"].as_str();
  }
  const std::vector<DiffLine> diff = line_diff(before, after);
  out.insert(out.end(), diff.begin(), diff.end());
}

// The file a file tool names, and for one that writes, what would change.
std::vector<DiffLine> file_details(const std::string& name, const Value& input, const std::string& path) {
  // Show where a symlink really leads.
  std::error_code ec;
  const std::string real = fs::weakly_canonical(path, ec).string();
  std::vector<DiffLine> out = {{'~', path + (ec || real == path ? "" : " -> " + real)}};
  if (name != "read_file") add_change(out, name, input, path);
  return out;
}

}  // namespace

std::vector<DiffLine> approval_details(const std::string& name, const Value& input, const std::string& cwd) {
  if (name == "bash") return command_details(input);
  if (name == "process" && input["input"].is_string()) return typed_details(input["input"].as_str());
  if (name == "apply_patch") return patch_details(input, cwd);
  if (name != "read_file" && name != "write_file" && name != "edit_file") return {{' ', input.dump()}};
  return file_details(name, input, tool_path(ToolContext{cwd, nullptr}, name, input));
}

}  // namespace ax
