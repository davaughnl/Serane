#include "tools.hpp"
#include "discovery.hpp"
#include "edit_hint.hpp"
#include "media.hpp"
#include "patch.hpp"

#include "file_io.hpp"
#include "process.hpp"
#include "digest.hpp"
#include "workspace.hpp"
#include "rpc.hpp"
#include "web.hpp"

#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <copyfile.h>
#else
#include <sys/xattr.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <vector>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace ax {

namespace {

using json::Array;
using json::Object;
using json::Value;

// What a read shows stays in the conversation and goes with every later request, so a read without a
// limit shows a few hundred lines, not a whole large file.
constexpr int kDefaultReadLines = 600;
constexpr size_t kMaxReadChars = 40000;      // read_file stops at the last line that fits
constexpr size_t kMaxLineLen = 2000;

Value prop(const char* type, const char* desc) {
  return Value(Object{{"type", type}, {"description", desc}});
}

Value tool(const char* name, const char* desc, Object props, Array required) {
  return Value(Object{
      {"name", name},
      {"description", desc},
      // Large inputs (file bodies) stream as generated; we validate ourselves.
      {"eager_input_streaming", true},
      {"input_schema", Value(Object{{"type", "object"},
                                    {"properties", Value(std::move(props))},
                                    {"required", Value(std::move(required))}})},
  });
}

ToolResult err(std::string msg) { return {std::move(msg), true}; }

bool get_str(const Value& in, const char* key, std::string& out, ToolResult& e, bool required = true) {
  const Value* v = in.find(key);
  if (!v || v->is_null()) {
    if (required) e = err(std::string("missing required parameter: ") + key);
    return !required;
  }
  if (!v->is_string()) {
    e = err(std::string("parameter '") + key + "' must be a string");
    return false;
  }
  out = v->as_str();
  return true;
}

fs::path resolve(const ToolContext& ctx, const std::string& p) {
  fs::path path(p);
  if (!p.empty() && p[0] == '~') {
    if (const char* home = std::getenv("HOME")) path = fs::path(home) / p.substr(p.size() > 1 ? 2 : 1);
  }
  if (path.is_absolute()) return path.lexically_normal();
  return (fs::path(ctx.cwd.empty() ? fs::current_path().string() : ctx.cwd) / path).lexically_normal();
}

}  // namespace

namespace {

// ---------------------------------------------------------------- tools

ToolResult read_file(const Value& in, const ToolContext& ctx) {
  ToolResult e;
  std::string path;
  if (!get_str(in, "path", path, e)) return e;
  if (in.find("outline") && !in["outline"].is_bool()) return err("outline must be a boolean");
  long offset = static_cast<long>(std::clamp(in["offset"].as_num(1), 1., 1e9));
  long limit = static_cast<long>(std::clamp(in["limit"].as_num(kDefaultReadLines), 0., 1e9));
  if (limit < 1) limit = kDefaultReadLines;

  const std::string resolved = resolve(ctx, path);
  if (std::FILE* f = std::fopen(resolved.c_str(), "rb")) {
    char head[64];
    const size_t got = std::fread(head, 1, sizeof head, f);
    std::fclose(f);
    if (const MediaKind kind = media_kind(std::string_view(head, got), resolved); kind != MediaKind::None)
      return read_media(kind, resolved, path, in, ctx);
  }
  std::string data, error;
  if (!read_all(resolved, data, error)) return err(error);
  if (std::string_view(data).substr(0, 8192).find('\0') != std::string_view::npos)
    return err("binary file, not shown: " + path);
  if (data.empty()) return {"(empty file)", false};

  if (in["outline"].as_bool() || in.find("symbol")) {
    if (in.find("symbol") && !in.find("limit")) limit = 150;
    auto selection = select_symbol(in, data, offset, limit);
    if (selection.is_error || in["outline"].as_bool()) return selection;
  }
  ToolResult res;
  res.file_digest = sha256(data);
  std::string& out = res.text;
  long lineno = 0, shown = 0;
  bool full = false;
  size_t pos = 0;
  char num[16];
  while (pos <= data.size()) {
    size_t nl = data.find('\n', pos);
    size_t end = nl == std::string::npos ? data.size() : nl;
    if (nl == std::string::npos && pos == data.size()) break;  // trailing newline
    ++lineno;
    std::string_view line(data.data() + pos, end - pos);
    if (shown > 0 && out.size() + std::min(line.size(), kMaxLineLen) + 32 > kMaxReadChars) full = true;
    if (lineno >= offset && shown < limit && !full) {
      std::snprintf(num, sizeof num, "%6ld\t", lineno);
      out += num;
      if (line.size() > kMaxLineLen) {
        out.append(line.substr(0, kMaxLineLen));
        out += " [line truncated]";
        if (!res.cut_line) res.cut_line = lineno;
      } else {
        out.append(line);
      }
      out.push_back('\n');
      ++shown;
    }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  if (offset > lineno)
    return err("offset " + std::to_string(offset) + " is past the end of " + path + " (" + std::to_string(lineno) +
               (lineno == 1 ? " line)" : " lines)"));
  res.first_line = offset;
  res.last_line = offset + shown - 1;
  res.total_lines = lineno;
  if (lineno >= offset + shown)
    out += "[" + std::to_string(lineno) + " lines total; showing " + std::to_string(offset) + "-" +
           std::to_string(offset + shown - 1) + ". Use offset/limit to read more.]\n";
  return res;
}

ToolResult write_file(const Value& in, const ToolContext& ctx) {
  ToolResult e;
  std::string path, content;
  if (!get_str(in, "path", path, e) || !get_str(in, "content", content, e)) return e;
  std::string error;
  if (!write_all(resolve(ctx, path), content, error, ctx.before_replace)) return err(error);
  ToolResult result{"Wrote " + lines_text(content) + " (" + std::to_string(content.size()) +
                        " bytes) to " + path, false};
  result.file_digest = sha256(content);
  return result;
}

// Turns \r\n into \n. A lone \r is kept.
std::string fold_crlf(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i)
    if (s[i] != '\r' || i + 1 >= s.size() || s[i + 1] != '\n') out.push_back(s[i]);
  return out;
}

struct Span {
  size_t begin, end;
};

std::vector<Span> find_spans(const std::string& data, const std::string& text) {
  std::vector<Span> out;
  for (size_t pos = data.find(text); pos != std::string::npos; pos = data.find(text, pos + text.size()))
    out.push_back({pos, pos + text.size()});
  return out;
}

// Moves spans of fold_crlf(data) to the same text in data.
void unfold_spans(const std::string& data, std::vector<Span>& spans) {
  size_t i = 0, folded = 0;
  auto to_data = [&](size_t target) {
    while (folded < target) {
      if (data[i] == '\r' && i + 1 < data.size() && data[i + 1] == '\n') ++i;
      ++i;
      ++folded;
    }
    return i;
  };
  for (Span& s : spans) {
    s.begin = to_data(s.begin);
    s.end = to_data(s.end);
  }
}

// Whether the text at a span uses \r\n: decided by the first line ending in
// it, else the next one after it, else the last one before it.
bool uses_crlf(const std::string& data, const Span& s) {
  size_t nl = data.find('\n', s.begin);
  if (nl == std::string::npos && s.begin > 0) nl = data.rfind('\n', s.begin - 1);
  return nl != std::string::npos && nl > 0 && data[nl - 1] == '\r';
}

ToolResult edit_file(const Value& in, const ToolContext& ctx) {
  ToolResult e;
  std::string path, old_s, new_s;
  if (!get_str(in, "path", path, e) || !get_str(in, "old_string", old_s, e) ||
      !get_str(in, "new_string", new_s, e))
    return e;
  bool all = in["replace_all"].as_bool(false);
  if (old_s.empty()) return err("old_string is empty; use write_file to create a file");
  if (old_s == new_s) return err("old_string and new_string are identical");

  fs::path p = resolve(ctx, path);
  std::string data, error;
  if (!read_all(p, data, error)) return err(error);

  // \n and \r\n match each other: models usually write \n whatever the file uses.
  const bool old_crlf = old_s.find("\r\n") != std::string::npos;
  const bool fold = old_crlf || data.find("\r\n") != std::string::npos;
  std::vector<Span> spans;
  if (!fold) {
    spans = find_spans(data, old_s);
  } else {
    const std::string folded = fold_crlf(data);
    spans = find_spans(folded, fold_crlf(old_s));
    if (spans.empty() && old_s.back() == '\r') {
      // Copied up to the \r of a \r\n: use the whole line ending in both strings.
      old_s.back() = '\n';
      if (!new_s.empty() && new_s.back() == '\r') new_s.pop_back();
      new_s.push_back('\n');
      spans = find_spans(folded, fold_crlf(old_s));
    }
    unfold_spans(data, spans);
  }
  const size_t count = spans.size();
  if (count == 0)
    return err("old_string not found in " + path +
               ". It must match exactly, including whitespace." + edit_hint(data, old_s));
  if (count > 1 && !all) {
    size_t line = 1, pos = 0;
    std::string locations;
    for (size_t i = 0; i < std::min<size_t>(count, 12); ++i) {
      while (pos < spans[i].begin)
        if (data[pos++] == '\n') ++line;
      locations += (i ? ", " : "") + std::to_string(line);
    }
    if (count > 12) locations += ", …";
    return err("old_string appears " + std::to_string(count) + " times in " + path + " at lines " + locations +
               ". Add surrounding context to make it unique, or set replace_all.");
  }

  const std::string new_lf = fold_crlf(new_s);
  std::string new_crlf;
  for (char c : new_lf) {
    if (c == '\n') new_crlf.push_back('\r');
    new_crlf.push_back(c);
  }
  std::string out;
  size_t last = 0;
  for (const Span& s : spans) {
    out.append(data, last, s.begin - last);
    // In \n text, a new \r\n is deliberate unless old_string had \r\n too.
    out += fold && uses_crlf(data, s) ? new_crlf : old_crlf ? new_lf : new_s;
    last = s.end;
  }
  out.append(data, last, std::string::npos);
  if (out == data)
    return err("no change: only the line endings differ, and edit_file keeps the file's. Use bash to convert them.");
  const auto original = sha256(data);
  const auto version = stamp_of(p);
  auto guard = [&]() -> std::string {
    if (stamp_of(p) != version || file_digest(p) != original)
      return "Not edited: " + path + " changed while the edit was prepared. Re-read it and retry.";
    return "";
  };
  if (!write_all(p, out, error, guard)) return err(error);
  const size_t at = count_lines(std::string_view(data).substr(0, spans[0].begin)) +
                    (spans[0].begin == 0 || data[spans[0].begin - 1] == '\n');
  const size_t made = all ? count : 1;
  ToolResult result{"Edited " + path + " (" + std::to_string(made) + " replacement" + (made == 1 ? " at" : "s, first at") +
                        " line " + std::to_string(at) + "; now " + lines_text(out) + ")",
                    false};
  result.file_digest = sha256(out);
  return result;
}

std::string first_line(const std::string& s, size_t max = 100) {
  std::string l = s.substr(0, s.find('\n'));
  if (l.size() > max) l = l.substr(0, max) + "…";
  else if (l.size() < s.size()) l += " …";
  return l;
}

}  // namespace

void append_note(ToolResult& result, const std::string& note) {
  if (result.content.is_array() && result.content.size() > 0)
    result.content.push(Value(Object{{"type", "text"}, {"text", note}}));
  else
    result.text += "\n\n" + note;
}

json::Value tool_definitions() {
  // Offer regex mode only where it can run, so a model never spends a call finding out.
  const bool regex = std::filesystem::path(which("rg")).is_absolute();
  return Value(Array{
      tool("search", "Search non-sensitive workspace files. Hits by path are [line, snippet, optional enclosing signature hint]. Pass next_offset as offset for more.",
           Object{{"mode", prop("string", regex ? "text (literal, default), regex (ripgrep), symbols or files"
                                                : "text (literal, default), symbols or files")},
                  {"query", prop("string", regex ? "Required for text and regex. Use (?i) for case-insensitive regex."
                                                 : "Required for text")},
                  {"glob", prop("string", "Relative path filter, e.g. src/*.cpp")},
                  {"offset", prop("integer", "Matches to skip")}}, Array{}),
      tool("read_file",
           "Read a text file. Output lines are prefixed with their 1-based line number and a tab "
           "(the prefix is not part of the file). Reads up to 600 lines; use offset and limit for "
           "more, or to read only the part you need. Also shows images (PNG, JPEG, GIF, WebP) and videos: "
           "a video comes as one sheet of evenly spaced frames.",
           Object{{"path", prop("string", "File path, absolute or relative to the working directory")},
                  {"outline", prop("boolean", "List likely declarations with line numbers only")},
                  {"symbol", prop("string", "Start at a unique declaration, up to 150 lines by default, stopping at the next peer")},
                  {"offset", prop("integer", "1-based line to start reading from")},
                  {"limit", prop("integer", "Maximum number of lines to return")},
                  {"start", prop("number", "Video: seconds to start from")},
                  {"end", prop("number", "Video: seconds to stop at")},
                  {"frames", prop("integer", "Video: frames to show, 1-16 (default 8; 1 gives one full-size frame)")}},
           Array{"path"}),
      tool("write_file",
           "Create or overwrite a file with the given content. Parent directories are created. "
           "All of an existing file must be read with read_file first. Prefer edit_file for changes to existing files.",
           Object{{"path", prop("string", "File path")},
                  {"content", prop("string", "The full file content")}},
           Array{"path", "content"}),
      tool("edit_file",
           "Replace an exact string in a file. old_string must match the file exactly, including "
           "whitespace and indentation, and must be unique unless replace_all is true. \\n and \\r\\n match "
           "each other, and the file's line endings are kept. Read the file "
           "first. Do not include line-number prefixes from read_file.",
           Object{{"path", prop("string", "File path")},
                  {"old_string", prop("string", "Exact text to replace")},
                  {"new_string", prop("string", "Replacement text")},
                  {"replace_all", prop("boolean", "Replace every occurrence (default false)")}},
           Array{"path", "old_string", "new_string"}),
      tool("apply_patch",
           "Change several files, or several places in a file, in one call: add, update, delete and move files. "
           "Use it instead of a series of edit_file or write_file calls. Format:\n"
           "*** Begin Patch\n"
           "*** Add File: path/new.ts\n"
           "+every line of the new file, each starting with +\n"
           "*** Update File: path/old.ts\n"
           "*** Move to: path/renamed.ts   (optional)\n"
           "@@ class Example   (optional: a line to find first, when the lines below aren't unique)\n"
           " an unchanged line, starting with a space\n"
           "-a line to remove\n"
           "+a line to add\n"
           "*** Delete File: path/gone.ts\n"
           "*** End Patch\n"
           "Give about 3 unchanged lines before and after each change; start another @@ section for the next change "
           "in the same file. Unchanged and removed lines must match the file. Paths are relative to the working "
           "directory. Nothing is written unless every change applies. Adding a file that exists replaces it, which "
           "needs all of it read first, as for write_file.",
           Object{{"patch", prop("string", "The whole patch, from *** Begin Patch to *** End Patch")}},
           Array{"patch"}),
      tool("bash",
           "Run a shell command with bash in the working directory and return stdout and stderr. Use it for "
           "search, builds, tests, servers and git. If it is still running after wait_ms, it keeps running and "
           "you get its process number for the process tool. Color codes and progress redraws are removed, and runs "
           "of identical lines are counted. Output over 10000 characters is truncated in the middle, keeping lines "
           "there that mention errors or warnings, and the result says which file has all of it. There is no input "
           "unless tty is true.",
           Object{{"command", prop("string", "The command to run")},
                  {"wait_ms", prop("integer", "How long to wait for it to finish, in milliseconds (default "
                                              "120000, or 10000 with tty; max 600000). Use a few seconds for servers and watchers")},
                  {"preview", prop("boolean", "Set false if you need the usual command output instead of a compact build preview")},
                  {"tty", prop("boolean", "Run it in a terminal, for programs that need one or ask for input "
                                          "(REPLs, debuggers, prompts). Returns once it has been quiet for a "
                                          "second. Not for full-screen programs (default false)")}},
           Array{"command"}),
      tool("process",
           "Check, wait for, type into or stop a process that bash left running. Returns its new output and "
           "status when the process ends, when wait_ms runs out or, if it has a terminal, when new output has "
           "been quiet for a second. You are told when a background process ends, so there is no need to poll: "
           "do other work, or wait with a long wait_ms.",
           Object{{"id", prop("integer", "The process number")},
                  {"input", prop("string", "Text to type; only for processes started with tty. Sent exactly as "
                                           "given, so end a line with \\n to press Enter. \\u0003 is Ctrl-C and "
                                           "\\u0004 is Ctrl-D")},
                  {"wait_ms", prop("integer", "How long to wait at most, in milliseconds (default 10000 with input, "
                                              "otherwise 30000; 0 checks at once; max 600000)")},
                  {"stop", prop("boolean", "Stop it and everything it started")}},
           Array{"id"}),
  });
}

json::Value mcp_tool_definition() {
  Value def = tool("mcp",
                   "Find and call tools of the user's MCP servers, which are listed between pikachu-tools tags. \"search\" finds tools by "
                   "what they do and gives their definitions; with a server and no query, it lists that server's tools. "
                   "\"describe\" gives one tool's definition. \"call\" calls one. You must have seen a tool's definition before you "
                   "call it: if you haven't, the call isn't run and you get the definition instead. "
                   "For several calls, or results you only need part of, let a bash command (without tty) call tools and print "
                   "just what you need: \"$PIKACHU_BIN\" mcp call <tool> '<input as JSON>' prints a result's data (as JSON if it's "
                   "structured). Use - as the input to read it from stdin. It exits with 1 if the tool failed and 3 if it "
                   "wasn't run. This stops working when bash stops waiting, so don't use it in the background.",
                   Object{{"action", prop("string", "What to do")},
                          {"query", prop("string", "search: a few words for what the tool does")},
                          {"server", prop("string", "search: only this server")},
                          {"tool", prop("string", "describe and call: the tool's full name, mcp__<server>__<tool>")},
                          {"input", prop("object", "call: the tool's input, as its definition says")}},
                   Array{"action"});
  def.find("input_schema")->find("properties")->find("action")->set("enum", Value(Array{"search", "describe", "call"}));
  return def;
}

bool unwrap_mcp(const std::string& name, const Value& input, std::string& tool, Value& tool_input) {
  // Only MCP tools, so this can't be another way to run ax's own.
  if (name != "mcp" || input["action"].as_str() != "call" || input["tool"].as_str().rfind("mcp__", 0) != 0) return false;
  const Value* given = input.find("input");
  Value args = given && !given->is_null() ? *given : Value(Object{});
  if (args.is_string()) {  // some models send it as text
    Value parsed;
    if (json::try_parse(args.as_str(), parsed)) args = std::move(parsed);
  }
  if (!args.is_object()) return false;
  tool = input["tool"].as_str();
  tool_input = std::move(args);
  return true;
}

bool is_builtin_tool(const std::string& name) {
  return name == "search" || name == "read_file" || is_file_write_tool(name) || name == "bash" || name == "process";
}

bool is_file_write_tool(const std::string& name) {
  return name == "write_file" || name == "edit_file" || name == "apply_patch";
}

std::string resolve_tool_path(const ToolContext& ctx, const std::string& path) { return resolve(ctx, path).string(); }

std::vector<std::string> tool_paths(const ToolContext& ctx, const std::string& name, const json::Value& input) {
  std::vector<std::string> out;
  if (name == "apply_patch") {
    for (const std::string& p : patch_paths(input)) out.push_back(resolve(ctx, p).string());
  } else if (std::string p = tool_path(ctx, name, input); !p.empty()) {
    out.push_back(std::move(p));
  }
  return out;
}


std::string tool_path(const ToolContext& ctx, const std::string& name, const json::Value& input) {
  if (name != "read_file" && name != "write_file" && name != "edit_file") return "";
  const std::string& p = input["path"].as_str();
  return p.empty() ? "" : resolve(ctx, p).string();
}

std::string tool_summary(const std::string& name, const json::Value& in) {
  if (name == "browser" || name == "computer") {
    std::string display = in["action"].as_str();
    for (const char* key : {"app", "origin", "url", "tab", "ref", "key"})
      if (const auto* v = in.find(key)) display += " " + std::string(key) + "=" + v->dump();
    return first_line(display, 240);
  }
  if (name == "search") return first_line(in["mode"].as_str() + " " + in["query"].as_str() + " " + in["glob"].as_str(), 160);
  if (is_web_tool(name)) return first_line(visible(web_summary(name, in)), 160);
  if (name == "bash") return first_line(in["command"].as_str(), 160);
  if (name == "process") {
    const std::string& text = in["input"].as_str();
    return std::to_string(static_cast<long>(std::clamp(in["id"].as_num(), 0.0, 1e9))) +
           (in["stop"].as_bool() ? ": stop" : text.empty() ? "" : ": type " + visible(first_line(text)));
  }
  if (name == "read_file") {
    std::string s = in["path"].as_str();
    if (in["outline"].as_bool()) s += " (outline)";
    if (in.find("symbol")) s += " " + in["symbol"].as_str();
    if (in.find("offset") || in.find("limit"))
      s += " (" + std::to_string(static_cast<long>(in["offset"].as_num(1))) + "+" +
           std::to_string(static_cast<long>(in["limit"].as_num(kDefaultReadLines))) + ")";
    return s;
  }
  if (name == "write_file")
    return in["path"].as_str() + " (" + std::to_string(in["content"].as_str().size()) + " bytes)";
  if (name == "edit_file") return in["path"].as_str();
  if (name == "apply_patch") {
    const auto paths = patch_paths(in);
    if (paths.empty()) return "(patch that doesn't parse)";
    std::string s;
    for (size_t i = 0; i < paths.size() && i < 4; ++i) s += (i ? ", " : "") + paths[i];
    if (paths.size() > 4) s += ", +" + std::to_string(paths.size() - 4) + " more";
    return first_line(s, 200);
  }
  if (name == "mcp") {
    std::string s = in["action"].as_str();
    for (const char* key : {"tool", "server", "query"})
      if (!in[key].as_str().empty()) s += " " + in[key].as_str();
    return first_line(s, 120);
  }
  if (name == "task") {
    std::string s = in["title"].as_str();
    for (const Value& t : in["tasks"].items()) s += (s.empty() ? "" : " · ") + t["id"].as_str() + " (" + t["role"].as_str() + ")";
    return first_line(visible(s), 160);
  }
  return first_line(in.dump(), 120);
}

size_t count_lines(std::string_view s) {
  return std::count(s.begin(), s.end(), '\n') + (!s.empty() && s.back() != '\n');
}

std::string lines_text(std::string_view s) {
  const size_t n = count_lines(s);
  return std::to_string(n) + (n == 1 ? " line" : " lines");
}

std::string clip_text(const std::string& s, size_t max) {
  if (s.size() <= max) return s;
  while (max > 0 && (static_cast<unsigned char>(s[max]) & 0xC0) == 0x80) --max;
  return s.substr(0, max);
}

std::string visible(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  char buf[16];
  for (size_t i = 0; i < s.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    auto at = [&](size_t k) { return i + k < s.size() ? static_cast<unsigned char>(s[i + k]) : 0u; };
    if ((c < 0x20 && c != '\n' && c != '\t' && !(c == '\r' && at(1) == '\n')) || c == 0x7f) {
      std::snprintf(buf, sizeof buf, "\\x%02x", c);
      out += buf;
      continue;
    }
    unsigned cp = 0;
    size_t len = 0;
    if (c == 0xC2 && (at(1) & 0xC0) == 0x80) cp = at(1), len = 2;
    else if (c == 0xD8 && at(1) == 0x9C) cp = 0x61C, len = 2;
    else if ((c & 0xF0) == 0xE0 && (at(1) & 0xC0) == 0x80 && (at(2) & 0xC0) == 0x80)
      cp = (c & 0x0Fu) << 12 | (at(1) & 0x3Fu) << 6 | (at(2) & 0x3Fu), len = 3;
    const bool hidden = (cp >= 0x80 && cp < 0xA0) || cp == 0xAD || cp == 0x61C ||
                        cp == 0x200B || cp == 0x200E || cp == 0x200F || (cp >= 0x2028 && cp <= 0x202E) ||
                        (cp >= 0x2060 && cp <= 0x206F) || cp == 0xFEFF;
    if (hidden) {
      std::snprintf(buf, sizeof buf, "\\u%04x", cp);
      out += buf;
      i += len - 1;
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

ToolResult run_tool(const std::string& name, const json::Value& input, const ToolContext& ctx) {
  if (!input.is_object()) return err("tool input must be a JSON object");
  try {
    if (name == "search") return search_workspace(input, ctx);
    if (is_web_tool(name)) return run_web_tool(name, input, ctx.cancel);
    if (name == "read_file") return read_file(input, ctx);
    if (name == "write_file") return write_file(input, ctx);
    if (name == "edit_file") return edit_file(input, ctx);
    if (name == "apply_patch") return apply_patch(input, ctx);
    if (name == "bash") {
      if (ctx.processes) return ctx.processes->run(input, ctx);
      Processes once;
      return once.run(input, ctx);
    }
    if (name == "process" && ctx.processes) return ctx.processes->control(input, ctx.cancel, ctx.stop_waiting);
  } catch (const std::exception& ex) {
    return err(std::string("tool failed: ") + ex.what());
  }
  return err("unknown tool: " + name);
}

}  // namespace ax
