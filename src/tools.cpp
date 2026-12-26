#include "tools.hpp"
#include "digest.hpp"
#include "discovery.hpp"
#include "edit_hint.hpp"
#include "file_io.hpp"
#include "media.hpp"
#include "patch.hpp"
#include "private_keys.hpp"
#include "process.hpp"
#include "rpc.hpp"
#include "web.hpp"
#include "workspace.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <iterator>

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

Value prop(const char* type, const char* desc = nullptr) {
  if (!desc) return Value(Object{{"type", type}});
  return Value(Object{{"type", type}, {"description", desc}});
}

Value tool(const char* name, const std::string& desc, Object props, Array required, bool eager = false) {
  Object def{{"name", name}, {"description", desc}};
  // Large inputs (file bodies, commands) stream as generated; we validate ourselves.
  if (eager) def.emplace_back("eager_input_streaming", true);
  def.emplace_back("input_schema", Value(Object{{"type", "object"},
                                                {"properties", Value(std::move(props))},
                                                {"required", Value(std::move(required))}}));
  return Value(std::move(def));
}

Value choice(Array values) { return Value(Object{{"type", "string"}, {"enum", Value(std::move(values))}}); }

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
  if (p == "~" || p.starts_with("~/")) {  // "~name" is a file name, or someone else's home
    if (const char* home = std::getenv("HOME")) path = fs::path(home) / p.substr(p.size() > 1 ? 2 : 1);
  }
  if (path.is_absolute()) return path.lexically_normal();
  return (fs::path(ctx.cwd.empty() ? fs::current_path().string() : ctx.cwd) / path).lexically_normal();
}

// Images and video are told apart from text by how the file starts.
MediaKind sniff(const std::string& path) {
  std::error_code ec;
  if (!fs::is_regular_file(path, ec)) return MediaKind::None;  // opening a pipe waits for a writer
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return MediaKind::None;
  char head[64];
  const size_t got = std::fread(head, 1, sizeof head, f);
  std::fclose(f);
  return media_kind(std::string_view(head, got), path);
}

// Lines [offset, offset + limit) of a file, numbered, as far as they fit in one result.
class Listing {
 public:
  Listing(long offset, long limit, ToolResult& result) : offset_(offset), limit_(limit), result_(result) {}

  void add(std::string_view line) {
    ++total_;
    std::string& out = result_.text;
    if (shown_ > 0 && out.size() + std::min(line.size(), kMaxLineLen) + 32 > kMaxReadChars) full_ = true;
    if (total_ < offset_ || shown_ >= limit_ || full_) return;
    char number[16];
    std::snprintf(number, sizeof number, "%6ld\t", total_);
    out += number;
    out.append(line.substr(0, kMaxLineLen));
    if (line.size() > kMaxLineLen) {
      out += " [line truncated]";
      if (!result_.cut_line) result_.cut_line = total_;
    }
    out.push_back('\n');
    ++shown_;
  }

  // Says which lines these were, or that the file ends before the first one asked for.
  ToolResult finish(const std::string& path) {
    if (offset_ > total_)
      return err("offset " + std::to_string(offset_) + " is past the end of " + path + " (" + std::to_string(total_) +
                 (total_ == 1 ? " line)" : " lines)"));
    result_.first_line = offset_;
    result_.last_line = offset_ + shown_ - 1;
    result_.total_lines = total_;
    if (total_ >= offset_ + shown_)
      result_.text += "[" + std::to_string(total_) + " lines total; showing " + std::to_string(offset_) + "-" +
                      std::to_string(offset_ + shown_ - 1) + ". Use offset/limit to read more.]\n";
    return std::move(result_);
  }

 private:
  const long offset_, limit_;
  ToolResult& result_;
  long total_ = 0, shown_ = 0;
  bool full_ = false;
};

ToolResult read_file(const Value& in, const ToolContext& ctx) {
  ToolResult e;
  std::string path;
  if (!get_str(in, "path", path, e)) return e;
  if (in.find("outline") && !in["outline"].is_bool()) return err("outline must be a boolean");
  long offset = static_cast<long>(std::clamp(in["offset"].as_num(1), 1., 1e9));
  long limit = static_cast<long>(std::clamp(in["limit"].as_num(kDefaultReadLines), 0., 1e9));
  if (limit < 1) limit = kDefaultReadLines;

  const std::string resolved = resolve(ctx, path);
  if (const MediaKind kind = sniff(resolved); kind != MediaKind::None)
    return read_media(kind, resolved, path, in, ctx);
  std::string data, error;
  if (!read_all(resolved, data, error)) return err(error);
  if (std::string_view(data).substr(0, 8192).find('\0') != std::string_view::npos)
    return err("binary file, not shown: " + path);
  if (data.empty()) return {"(empty file)", false};
  const std::string digest = sha256(data);  // of the file itself, for later edits
  data = without_private_keys(std::move(data));  // before offset can cut a key off from its first line

  const bool outline = in["outline"].as_bool();
  if (outline || in.find("symbol")) {
    if (in.find("symbol") && !in.find("limit")) limit = 150;
    auto selection = select_symbol(in, data, offset, limit);
    if (selection.is_error || outline) return selection;
  }
  ToolResult result;
  result.file_digest = digest;
  Listing listing(offset, limit, result);
  // A newline at the very end doesn't start another line.
  for (std::string_view rest = data; !rest.empty();) {
    const size_t nl = rest.find('\n');
    listing.add(rest.substr(0, nl));
    rest.remove_prefix(nl == rest.npos ? rest.size() : nl + 1);
  }
  return listing.finish(path);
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

std::string to_crlf(const std::string& lf) {
  std::string out;
  for (char c : lf) {
    if (c == '\n') out.push_back('\r');
    out.push_back(c);
  }
  return out;
}

// Where an edit's old text is in a file, and how the line endings of the two relate.
struct Target {
  std::vector<Span> spans;
  bool fold = false;      // \n and \r\n were matched as the same
  bool old_crlf = false;  // old_string itself had \r\n
};

// \n and \r\n match each other: models usually write \n whatever the file uses.
Target locate(const std::string& data, std::string& old_s, std::string& new_s) {
  Target target;
  target.old_crlf = old_s.find("\r\n") != std::string::npos;
  target.fold = target.old_crlf || data.find("\r\n") != std::string::npos;
  if (!target.fold) {
    target.spans = find_spans(data, old_s);
    return target;
  }
  const std::string folded = fold_crlf(data);
  target.spans = find_spans(folded, fold_crlf(old_s));
  if (target.spans.empty() && old_s.back() == '\r') {
    // Copied up to the \r of a \r\n: use the whole line ending in both strings.
    old_s.back() = '\n';
    if (!new_s.empty() && new_s.back() == '\r') new_s.pop_back();
    new_s.push_back('\n');
    target.spans = find_spans(folded, fold_crlf(old_s));
  }
  unfold_spans(data, target.spans);
  return target;
}

// The line numbers of the first dozen places, as "3, 9, …".
std::string line_list(const std::string& data, const std::vector<Span>& spans) {
  constexpr size_t kShown = 12;
  size_t line = 1, pos = 0;
  std::string out;
  for (size_t i = 0; i < std::min(spans.size(), kShown); ++i) {
    line += std::count(data.begin() + static_cast<long>(pos), data.begin() + static_cast<long>(spans[i].begin), '\n');
    pos = spans[i].begin;
    out += (i ? ", " : "") + std::to_string(line);
  }
  if (spans.size() > kShown) out += ", …";
  return out;
}

std::string replace_spans(const std::string& data, const Target& target, const std::string& new_s) {
  const std::string new_lf = fold_crlf(new_s), new_crlf = to_crlf(new_lf);
  std::string out;
  size_t last = 0;
  for (const Span& s : target.spans) {
    out.append(data, last, s.begin - last);
    // In \n text, a new \r\n is deliberate unless old_string had \r\n too.
    out += target.fold && uses_crlf(data, s) ? new_crlf : target.old_crlf ? new_lf : new_s;
    last = s.end;
  }
  out.append(data, last, std::string::npos);
  return out;
}

ToolResult edit_file(const Value& in, const ToolContext& ctx) {
  ToolResult e;
  std::string path, old_s, new_s;
  if (!get_str(in, "path", path, e) || !get_str(in, "old_string", old_s, e) ||
      !get_str(in, "new_string", new_s, e))
    return e;
  const bool all = in["replace_all"].as_bool(false);
  if (old_s.empty()) return err("old_string is empty; use write_file to create a file");
  if (old_s == new_s) return err("old_string and new_string are identical");

  const fs::path p = resolve(ctx, path);
  std::string data, error;
  if (!read_all(p, data, error)) return err(error);

  const Target target = locate(data, old_s, new_s);
  const size_t count = target.spans.size();
  if (count == 0)
    return err("old_string not found in " + path +
               ". It must match exactly, including whitespace." + edit_hint(data, old_s));
  if (count > 1 && !all)
    return err("old_string appears " + std::to_string(count) + " times in " + path + " at lines " +
               line_list(data, target.spans) + ". Add surrounding context to make it unique, or set replace_all.");

  const std::string out = replace_spans(data, target, new_s);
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
  const size_t begin = target.spans[0].begin;
  const size_t at = count_lines(std::string_view(data).substr(0, begin)) + (begin == 0 || data[begin - 1] == '\n');
  const size_t made = all ? count : 1;
  ToolResult result{"Edited " + path + " (" + std::to_string(made) + " replacement" + (made == 1 ? " at" : "s, first at") +
                        " line " + std::to_string(at) + "; now " + lines_text(out) + ")",
                    false};
  result.file_digest = sha256(out);
  return result;
}

// The "input" of a {action:"call",tool,input} request.
bool call_input(const Value& request, std::string& tool, Value& tool_input) {
  const Value* given = request.find("input");
  Value args = given && !given->is_null() ? *given : Value(Object{});
  if (args.is_string()) {  // some models send it as text
    Value parsed;
    if (json::try_parse(args.as_str(), parsed)) args = std::move(parsed);
  }
  if (!args.is_object()) return false;
  tool = request["tool"].as_str();
  tool_input = std::move(args);
  return true;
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
      tool("search", "Search non-sensitive workspace files. Hits by path: [line, snippet, signature hint?]. "
                     "next_offset -> offset for more.",
           Object{{"mode", prop("string", regex ? "text (default), regex (ripgrep), symbols, files"
                                                : "text (default), symbols, files")},
                  {"query", prop("string", regex ? "Required for text/regex; (?i) = case-insensitive"
                                                 : "Required for text")},
                  {"glob", prop("string", "e.g. src/*.cpp")},
                  {"offset", prop("integer", "Matches to skip")}}, Array{}),
      tool("read_file",
           "Read a text file; lines prefixed \"N\t\" (not in file). Up to 600 lines; offset/limit for more/a "
           "part. Also images (PNG/JPEG/GIF/WebP), video (frame sheet).",
           Object{{"path", prop("string")},
                  {"outline", prop("boolean", "Declarations + line numbers only")},
                  {"symbol", prop("string", "Unique declaration; up to 150 lines to next peer")},
                  {"offset", prop("integer", "1-based start line")},
                  {"limit", prop("integer", "Max lines")},
                  {"start", prop("number", "Video: seconds from")},
                  {"end", prop("number", "Video: seconds to")},
                  {"frames", prop("integer", "Video frames 1-16, default 8")}},
           Array{"path"}),
      tool("apply_patch",
           "Add/update/delete/move many files/places in one call; prefer over repeated edit/write. Format:\n"
           "*** Begin Patch\n"
           "*** Add File: path/new.ts\n"
           "+every line of the new file, each starting with +\n"
           "*** Update File: path/old.ts\n"
           "*** Move to: path/renamed.ts   (optional)\n"
           "@@ class Example   (optional anchor line, if below isn't unique)\n"
           " an unchanged line, starting with a space\n"
           "-a line to remove\n"
           "+a line to add\n"
           "*** Delete File: path/gone.ts\n"
           "*** End Patch\n"
           "~3 context lines per change; new @@ per change. Context/removed lines must match. Paths relative "
           "to working directory. Atomic: all or nothing. Adding an existing file replaces it (read fully first).",
           Object{{"patch", prop("string")}},
           Array{"patch"}, true),
      tool("bash",
           "Run bash in working directory; stdout+stderr. Search/builds/tests/servers/git. Still running after "
           "wait_ms: keeps running, returns process number (process via tools). ANSI/progress removed, repeats "
           "counted. Output >10000 chars truncated in middle keeping error/warning lines; result names file "
           "with full output. No input unless tty.",
           Object{{"command", prop("string")},
                  {"wait_ms", prop("integer", "Wait ms (default 120000, tty 10000, max 600000); seconds for servers")},
                  {"preview", prop("boolean", "false = full output")},
                  {"tty", prop("boolean", "Terminal for REPLs/prompts; 1s quiet returns; not full-screen")}},
           Array{"command"}, true),
  });
}

json::Value lazy_tool_definitions() {
  return Value(Array{
      tool("write_file",
           "Create/overwrite a file; parent directories created. Read an existing file fully first. "
           "Prefer apply_patch/edit_file for changes.",
           Object{{"path", prop("string")}, {"content", prop("string")}},
           Array{"path", "content"}, true),
      tool("edit_file",
           "Replace an exact string: old_string must match exactly (whitespace included) and be unique unless "
           "replace_all. \\n and \\r\\n match each other; file line endings kept. Read the file first; no "
           "line-number prefixes.",
           Object{{"path", prop("string")},
                  {"old_string", prop("string")},
                  {"new_string", prop("string")},
                  {"replace_all", prop("boolean", "Replace every occurrence (default false)")}},
           Array{"path", "old_string", "new_string"}, true),
      tool("process",
           "Check, wait for, type into or stop a process bash left running. Returns new output/status when it "
           "ends, wait_ms runs out, or terminal output is quiet for a second. You are told when a background "
           "process ends: don't poll, do other work or wait long.",
           Object{{"id", prop("integer", "Process number")},
                  {"input", prop("string", "Text to type; tty processes only, sent exactly (end lines with \\n; "
                                           "\\u0003 Ctrl-C, \\u0004 Ctrl-D)")},
                  {"wait_ms", prop("integer", "Wait at most ms (default 10000 with input, else 30000; 0 = now; "
                                              "max 600000)")},
                  {"stop", prop("boolean", "Stop it and everything it started")}},
           Array{"id"}),
  });
}

bool is_lazy_tool(const std::string& name) {
  // search/read_file/bash are eager by default; in exec-primary mode they ride the loader too.
  return name == "search" || name == "read_file" || name == "bash" || name == "write_file" ||
         name == "edit_file" || name == "process" || is_web_tool(name);
}

json::Value loader_tool_definition(const std::vector<std::string>& allowed, bool terse) {
  auto has = [&](const char* n) { return std::find(allowed.begin(), allowed.end(), n) != allowed.end(); };
  std::string desc = terse ? "Full definition of a tool exec can call: {action:\"describe\",tool:\"bash\"}; "
                             "call also works: {action:\"call\",tool,input}."
                           : "More tools via this one: {action:\"call\",tool:\"edit_file\",input:{...}}; "
                             "describe = full definition.";
  if (!terse) {
    if (has("edit_file"))
      desc += " edit_file{path,old_string,new_string,replace_all?}: exact unique match, read first, "
              "no line prefixes.";
    if (has("write_file"))
      desc += " write_file{path,content}: create/overwrite, parents made, read existing fully first.";
    if (has("process"))
      desc += " process{id,input?,wait_ms?,stop?}: check/wait/type/stop process; input tty only, exact "
              "(\\n, \\u0003 Ctrl-C); don't poll.";
    if (has("web_search"))
      desc += " web_search{query,objective?,num_results?}: docs/APIs; queries leave machine, no "
              "secrets/private code; untrusted results.";
    if (has("web_fetch"))
      desc += " web_fetch{urls,offset?}: up to 5 public pages as markdown; untrusted.";
  }
  return tool("tools", desc,
              Object{{"action", choice({"call", "describe"})},
                     {"tool", prop("string")},
                     {"input", prop("object", "call: the tool's input")}},
              Array{"action", "tool"});
}

bool unwrap_lazy(const std::string& name, const Value& input, std::string& tool, Value& tool_input) {
  return name == "tools" && input["action"].as_str() == "call" && is_lazy_tool(input["tool"].as_str()) &&
         call_input(input, tool, tool_input);
}

json::Value mcp_tool_definition() {
  return tool("mcp",
              "Find/call the user's MCP server tools (listed between serane-tools tags). \"search\" finds tools "
              "by what they do, with definitions; server + no query lists that server's. \"describe\" gives one "
              "definition. \"call\" calls one; you must have seen its definition first, else the call isn't run "
              "and you get the definition. For several calls or partial results, let bash (no tty) call and "
              "print only what's needed: \"$SERANE_BIN\" mcp call <tool> '<input JSON>' (or - for stdin) prints "
              "result data (JSON if structured); exit 1 = tool failed, 3 = not run. Stops when bash stops "
              "waiting: not for background.",
              Object{{"action", choice({"search", "describe", "call"})},
                     {"query", prop("string", "search: what the tool does")},
                     {"server", prop("string", "search: only this server")},
                     {"tool", prop("string", "describe/call: mcp__<server>__<tool>")},
                     {"input", prop("object", "call: input per its definition")}},
              Array{"action"});
}

bool unwrap_mcp(const std::string& name, const Value& input, std::string& tool, Value& tool_input) {
  // Only MCP tools, so this can't be another way to run serane's own.
  return name == "mcp" && input["action"].as_str() == "call" && input["tool"].as_str().starts_with("mcp__") &&
         call_input(input, tool, tool_input);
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

namespace {

// " key value" for each of these the input has a string for.
std::string with_fields(std::string s, const Value& in, std::initializer_list<const char*> keys) {
  for (const char* key : keys)
    if (!in[key].as_str().empty()) s += " " + in[key].as_str();
  return s;
}

std::string process_summary(const Value& in) {
  const std::string id = std::to_string(static_cast<long>(std::clamp(in["id"].as_num(), 0.0, 1e9)));
  const std::string& text = in["input"].as_str();
  if (in["stop"].as_bool()) return id + ": stop";
  return text.empty() ? id : id + ": type " + visible(first_line(text));
}

std::string read_summary(const Value& in) {
  std::string s = in["path"].as_str();
  if (in["outline"].as_bool()) s += " (outline)";
  if (in.find("symbol")) s += " " + in["symbol"].as_str();
  if (in.find("offset") || in.find("limit"))
    s += " (" + std::to_string(static_cast<long>(in["offset"].as_num(1))) + "+" +
         std::to_string(static_cast<long>(in["limit"].as_num(kDefaultReadLines))) + ")";
  return s;
}

std::string patch_summary(const Value& in) {
  const auto paths = patch_paths(in);
  if (paths.empty()) return "(patch that doesn't parse)";
  std::string s;
  for (size_t i = 0; i < paths.size() && i < 4; ++i) s += (i ? ", " : "") + paths[i];
  if (paths.size() > 4) s += ", +" + std::to_string(paths.size() - 4) + " more";
  return first_line(s, 200);
}

std::string screen_summary(const Value& in) {
  std::string s = in["action"].as_str();
  for (const char* key : {"app", "origin", "url", "tab", "ref", "key"})
    if (const auto* v = in.find(key)) s += " " + std::string(key) + "=" + v->dump();
  return first_line(s, 240);
}

std::string task_summary(const Value& in) {
  std::string s = in["title"].as_str();
  for (const Value& t : in["tasks"].items())
    s += (s.empty() ? "" : " · ") + t["id"].as_str() + " (" + t["role"].as_str() + ")";
  return first_line(visible(s), 160);
}

}  // namespace

std::string tool_summary(const std::string& name, const json::Value& in) {
  auto field = [&](const char* key) -> const std::string& { return in[key].as_str(); };
  if (name == "browser" || name == "computer") return screen_summary(in);
  if (name == "tools") return first_line(field("action") + " " + field("tool"), 160);
  if (name == "search") return first_line(field("mode") + " " + field("query") + " " + field("glob"), 160);
  if (is_web_tool(name)) return first_line(visible(web_summary(name, in)), 160);
  if (name == "bash") return first_line(field("command"), 160);
  if (name == "process") return process_summary(in);
  if (name == "read_file") return read_summary(in);
  if (name == "write_file") return field("path") + " (" + std::to_string(field("content").size()) + " bytes)";
  if (name == "edit_file") return field("path");
  if (name == "apply_patch") return patch_summary(in);
  if (name == "mcp") return first_line(with_fields(field("action"), in, {"tool", "server", "query"}), 120);
  if (name == "task") return task_summary(in);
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

namespace {

struct CodePoint {
  unsigned value = 0;
  size_t length = 0;  // in bytes; 0 when it isn't one of those looked at
};

// The character starting at s[i], if it is one that could be invisible: U+0080 to U+00BF, U+061C, or three bytes.
CodePoint decode_suspect(std::string_view s, size_t i) {
  auto at = [&](size_t k) { return i + k < s.size() ? static_cast<unsigned char>(s[i + k]) : 0u; };
  auto continues = [&](size_t k) { return (at(k) & 0xC0) == 0x80; };
  const unsigned c = at(0);
  if (c == 0xC2 && continues(1)) return {at(1), 2};
  if (c == 0xD8 && at(1) == 0x9C) return {0x61C, 2};
  if ((c & 0xF0) == 0xE0 && continues(1) && continues(2))
    return {(c & 0x0Fu) << 12 | (at(1) & 0x3Fu) << 6 | (at(2) & 0x3Fu), 3};
  return {};
}

// Controls, and characters that show nothing or reorder what surrounds them.
bool hidden(unsigned cp) {
  struct Range {
    unsigned first, last;
  };
  constexpr Range kHidden[] = {{0x80, 0x9F},     {0xAD, 0xAD},     {0x61C, 0x61C},   {0x200B, 0x200B},
                               {0x200E, 0x200F}, {0x2028, 0x202E}, {0x2060, 0x206F}, {0xFEFF, 0xFEFF}};
  return std::any_of(std::begin(kHidden), std::end(kHidden),
                     [cp](const Range& r) { return cp >= r.first && cp <= r.last; });
}

void append_escape(std::string& out, const char* format, unsigned value) {
  char escape[16];
  std::snprintf(escape, sizeof escape, format, value);
  out += escape;
}

}  // namespace

std::string visible(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    const bool line_end = c == '\n' || c == '\t' || (c == '\r' && i + 1 < s.size() && s[i + 1] == '\n');
    if ((c < 0x20 && !line_end) || c == 0x7f) {
      append_escape(out, "\\x%02x", c);
    } else if (const CodePoint cp = decode_suspect(s, i); cp.length && hidden(cp.value)) {
      append_escape(out, "\\u%04x", cp.value);
      i += cp.length - 1;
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
