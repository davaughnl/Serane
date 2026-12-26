#include "approvals.hpp"

#include "danger.hpp"
#include "file_io.hpp"
#include "patch.hpp"
#include "path_policy.hpp"
#include "shell_policy.hpp"
#include "tools.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>

#include <cstdlib>
#include <map>
#include <set>

namespace fs = std::filesystem;

namespace ax {

using json::Array;
using json::Object;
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

bool ends_with(const std::string& s, const std::string& end) {
  return s.size() > end.size() && s.compare(s.size() - end.size(), end.size(), end) == 0;
}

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
  if (word.empty() || word[0] == '-') return false;
  for (const char* e : exts)
    if (ends_with(word, e)) return true;
  return false;
}

}  // namespace

bool dev_command(const std::vector<std::string>& w) {
  if (w.empty() || w[0].empty()) return false;
  const std::string& prog = w[0];
  // A program in the workspace, such as ./build/tests. Never one found through PATH by a path.
  if (prog.rfind("./", 0) == 0) return prog.size() > 2 && prog.find("/../") == std::string::npos;
  if (prog.find('/') != std::string::npos) return false;

  // Subcommands that build, check or run the workspace. Not install, publish or anything
  // that downloads, since those reach outside it.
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
  if (auto it = tools.find(prog); it != tools.end()) {
    const std::string* sub = subcommand(w);
    return sub && it->second.count(*sub) > 0;
  }

  static const std::set<std::string> builders = {"make", "gmake", "ninja", "ctest", "pytest", "py.test", "tsc",
                                                 "cc", "c++", "gcc", "g++", "clang", "clang++", "rustc", "javac"};
  if (builders.count(prog)) return true;
  if (prog == "cmake") return !has_word(w, {"-E", "-P", "--install"});  // -E and -P run anything; --install writes out
  if (prog == "mkdir") {
    for (size_t i = 1; i < w.size(); ++i)
      if (!w[i].empty() && w[i][0] == '-' && w[i] != "-p") return false;
    return w.size() > 1;
  }
  if (prog == "touch") {
    for (size_t i = 1; i < w.size(); ++i)
      if (!w[i].empty() && w[i][0] == '-') return false;
    return w.size() > 1;
  }
  if (prog == "python" || prog == "python3") {
    static const std::set<std::string> modules = {"pytest", "unittest", "py_compile", "compileall", "mypy"};
    if (w.size() > 2 && w[1] == "-m") return modules.count(w[2]) > 0;
    return w.size() > 1 && script_file(w[1], {".py"});  // not -c: that's code, not the workspace's
  }
  if (prog == "node") {
    if (w.size() > 1 && w[1] == "--test") return true;
    return w.size() > 1 && script_file(w[1], {".js", ".mjs", ".cjs"});
  }
  return false;
}

// ---------------------------------------------------------------- tool calls

namespace {

// The gx app puts all of its tools behind this one, which can do anything from reading a page to running commands.
bool is_gx_wrapper(const std::string& name) {
  static const std::string end = "__gx_use_tool";
  return name.rfind("mcp__", 0) == 0 && name.size() > end.size() &&
         name.compare(name.size() - end.size(), end.size(), end) == 0;
}

// The ordinary ways to use a page, which "always" covers together.
bool browser_control(const std::string& tool) {
  return tool == "browser_open" || tool == "browser_navigate" || tool == "browser_click" || tool == "browser_type" ||
         tool == "browser_press";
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
  for (const char c : tool)
    if (!std::islower(static_cast<unsigned char>(c)) && !std::isdigit(static_cast<unsigned char>(c)) && c != '_') return "";
  return tool.size() > 64 ? "" : tool;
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

bool tool_needs_approval(const std::string& name, const Value& input, const std::string& cwd,
                         const std::string& log_dir, const AutoPolicy& policy) {
  if (name == "search") return false;
  if (name == "bash") return wants_terminal(input) || !can_auto_run(input["command"].as_str(), cwd, log_dir, policy);
  if (name == "process") {  // typing can run anything; checking on or stopping our own processes can't
    const Value* v = input.find("input");
    return v && !v->is_null() && !(v->is_string() && v->as_str().empty());
  }
  // Undo can put back what an ordinary write changes.
  // A patch that doesn't parse can't change anything: running it only returns the error.
  if (name == "apply_patch" && patch_paths(input).empty()) return false;
  if (is_file_write_tool(name)) return !policy.edits || !ordinary_writes(name, input, cwd);
  const std::string path = tool_path(ToolContext{cwd, nullptr}, name, input);
  if (name != "read_file") return true;
  return !path.empty() && sensitive_path(path, cwd, true, log_dir, true, policy.outside);
}

std::string always_key(const std::string& name, const json::Value& input, const std::string& cwd) {
  if (is_file_write_tool(name)) return ordinary_writes(name, input, cwd) ? name : "";
  if (name == "read_file") return "read_file=" + input["path"].as_str();  // it only asks for sensitive paths
  if (name == "browser" || name == "computer") return "";  // never remember permission across UI states
  if (name == "process" || (name == "bash" && wants_terminal(input))) return "";  // typing is never remembered
  if (is_gx_wrapper(name)) {
    const std::string tool = gx_tool(name, input);
    if (tool.empty() || tool == "terminal_write") return "";  // typing is never remembered
    if (browser_control(tool)) return name + ":browser";
    if (tool.rfind("browser_", 0) == 0 || tool.rfind("desktop_", 0) == 0 || tool == "terminal_read") return name + ":" + tool;
    return name + "=" + input.dump();  // terminal_run, run_app and the like run commands
  }
  if (name != "bash") return name;
  return bash_always_key(input["command"].as_str());
}

std::string always_label(const std::string& name, const json::Value& input, const std::string& cwd) {
  std::string key = always_key(name, input, cwd);
  if (key.empty()) return "";
  if (name == "read_file") return "reading this file";
  if (is_file_write_tool(name)) return name + " on ordinary files in this folder";
  if (is_gx_wrapper(name)) {
    const std::string tool = gx_tool(name, input);
    if (browser_control(tool)) return "opening pages, clicking and typing in the gx browser";
    return key.rfind(name + "=", 0) == 0 ? "this exact " + tool + " call" : "all " + tool + " calls";
  }
  if (name != "bash") return "all " + name + " calls";
  return key.rfind("bash:", 0) == 0 ? "`" + key.substr(5) + " …` commands" : "this exact command";
}

bool always_covers(const std::string& key, const std::string& name, const json::Value& input, const std::string& cwd) {
  return !key.empty() && key == always_key(name, input, cwd);
}


std::vector<DiffLine> approval_details(const std::string& name, const Value& input, const std::string& cwd) {
  std::vector<DiffLine> out;
  if (name == "bash") {
    const std::string& cmd = input["command"].as_str();
    for (size_t pos = 0; pos <= cmd.size();) {
      size_t nl = cmd.find('\n', pos);
      if (nl == std::string::npos) nl = cmd.size();
      out.push_back({' ', (pos == 0 ? "$ " : "  ") + cmd.substr(pos, nl - pos)});
      pos = nl + 1;
    }
    if (wants_terminal(input)) out.push_back({'~', "(runs in a terminal; anything typed into it is approved separately)"});
    if (const std::string why = dangerous_reason(cmd); !why.empty())
      out.push_back({'~', "(asks every time: it " + why + ")"});
    return out;
  }
  if (name == "process" && input["input"].is_string()) {
    const std::string& text = input["input"].as_str();
    for (size_t pos = 0; pos < text.size();) {
      const size_t nl = std::min(text.find('\n', pos), text.size());
      out.push_back({' ', (pos == 0 ? "> " : "  ") + text.substr(pos, nl - pos)});
      pos = nl + 1;
    }
    if (!text.empty() && text.back() != '\n' && text.back() != '\r') out.push_back({'~', "(without pressing Enter)"});
    return out;
  }
  if (name == "apply_patch") return patch_details(input, cwd);
  const std::string path = tool_path(ToolContext{cwd, nullptr}, name, input);
  if (name != "read_file" && name != "write_file" && name != "edit_file") {
    out.push_back({' ', input.dump()});
    return out;
  }
  // Show where a symlink really leads.
  std::error_code ec;
  const std::string real = fs::weakly_canonical(path, ec).string();
  out.push_back({'~', path + (ec || real == path ? "" : " -> " + real)});
  if (name == "read_file") return out;

  std::vector<DiffLine> diff;
  if (name == "edit_file") {
    if (input["replace_all"].as_bool(false)) out.push_back({'~', "(replaces every occurrence)"});
    diff = line_diff(input["old_string"].as_str(), input["new_string"].as_str());
  } else {
    std::string old;
    const bool have_old = current_text(path, old);
    if (!have_old) out.push_back({'~', fs::exists(path, ec) ? "(replaces a file that can't be shown)" : "(new file)"});
    diff = line_diff(old, input["content"].as_str());
  }
  out.insert(out.end(), diff.begin(), diff.end());
  return out;
}


}  // namespace ax
