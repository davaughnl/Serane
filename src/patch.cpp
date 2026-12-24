#include "patch.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <optional>
#include <set>
#include <tuple>

#include "digest.hpp"
#include "file_io.hpp"
#include "workspace.hpp"

namespace fs = std::filesystem;

namespace ax {

namespace {

constexpr std::string_view kBegin = "*** Begin Patch", kEnd = "*** End Patch", kAdd = "*** Add File: ",
                           kDelete = "*** Delete File: ", kUpdate = "*** Update File: ", kMove = "*** Move to: ",
                           kEndOfFile = "*** End of File";

std::string_view trim(std::string_view s) {
  const char* ws = " \t\r\n\f\v";
  const size_t a = s.find_first_not_of(ws);
  if (a == std::string_view::npos) return {};
  return s.substr(a, s.find_last_not_of(ws) - a + 1);
}

std::string_view trim_end(std::string_view s) {
  const size_t e = s.find_last_not_of(" \t\r\n\f\v");
  return e == std::string_view::npos ? std::string_view{} : s.substr(0, e + 1);
}

bool starts(std::string_view s, std::string_view prefix) { return s.substr(0, prefix.size()) == prefix; }

// "@@ -12,5 +12,6 @@ ...": a unified diff's line numbers, not a line of the file.
bool unified_header(std::string_view line) {
  size_t i = 3;
  auto range = [&](char sign) {
    if (i >= line.size() || line[i] != sign) return false;
    const size_t digits = ++i;
    while (i < line.size() && (std::isdigit(static_cast<unsigned char>(line[i])) || line[i] == ',')) ++i;
    return i > digits;
  };
  if (!range('-') || i >= line.size() || line[i++] != ' ' || !range('+')) return false;
  return line.substr(i, 3) == " @@" || i == line.size();
}

bool is_file_header(std::string_view line) {
  return starts(line, kAdd) || starts(line, kDelete) || starts(line, kUpdate) || trim(line) == kEnd;
}

std::vector<std::string> split_lines(std::string_view text) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos <= text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) nl = text.size();
    std::string_view line = text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    out.emplace_back(line);
    pos = nl + 1;
  }
  return out;
}

std::string clip(std::string_view s, size_t max = 120) {
  return s.size() <= max ? std::string(s) : std::string(s.substr(0, max)) + "…";
}

// Typographic dashes, quotes and spaces as their ASCII forms, as Codex's last matching pass does.
std::string normalise(std::string_view s) {
  s = trim(s);
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    unsigned cp = c;
    size_t len = 1;
    if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) cp = (c & 0x1Fu) << 6 | (s[i + 1] & 0x3F), len = 2;
    else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) cp = (c & 0x0Fu) << 12 | (s[i + 1] & 0x3F) << 6 | (s[i + 2] & 0x3F), len = 3;
    char ascii = 0;
    if ((cp >= 0x2010 && cp <= 0x2015) || cp == 0x2212) ascii = '-';
    else if (cp >= 0x2018 && cp <= 0x201B) ascii = '\'';
    else if (cp >= 0x201C && cp <= 0x201F) ascii = '"';
    else if (cp == 0xA0 || (cp >= 0x2002 && cp <= 0x200A) || cp == 0x202F || cp == 0x205F || cp == 0x3000) ascii = ' ';
    if (ascii) out.push_back(ascii);
    else out.append(s.substr(i, len));
    i += len;
  }
  return out;
}

// Where pattern starts in lines, at or after `start`; at the end of the file if eof. Tries exact
// matches first, then looser ones.
std::optional<size_t> seek(const std::vector<std::string>& lines, const std::vector<std::string>& pattern, size_t start,
                           bool eof) {
  if (pattern.empty()) return start;
  if (pattern.size() > lines.size()) return std::nullopt;
  const size_t last = lines.size() - pattern.size();
  const size_t from = eof ? std::max(last, start) : start;
  using Same = bool (*)(const std::string&, const std::string&);
  const Same passes[] = {
      [](const std::string& a, const std::string& b) { return a == b; },
      [](const std::string& a, const std::string& b) { return trim_end(a) == trim_end(b); },
      [](const std::string& a, const std::string& b) { return trim(a) == trim(b); },
      [](const std::string& a, const std::string& b) { return normalise(a) == normalise(b); },
  };
  for (Same same : passes)
    for (size_t i = from; i <= last; ++i) {
      size_t k = 0;
      while (k < pattern.size() && same(lines[i + k], pattern[k])) ++k;
      if (k == pattern.size()) return i;
    }
  return std::nullopt;
}

const char* kFormat =
    "The patch must start with '*** Begin Patch' and end with '*** End Patch'. Each file starts with "
    "'*** Add File: <path>' (then every line starts with +), '*** Delete File: <path>', or "
    "'*** Update File: <path>' (optionally '*** Move to: <path>'), then sections that start with '@@' or "
    "'@@ <a line to find first>', with lines starting with ' ' (unchanged), '-' (removed) or '+' (added).";

}  // namespace

bool parse_patch(const std::string& text, std::vector<PatchFile>& files, std::string& error) {
  files.clear();
  std::vector<std::string> lines = split_lines(trim(text));
  auto bounded = [&] { return lines.size() >= 2 && trim(lines.front()) == kBegin && trim(lines.back()) == kEnd; };
  if (!bounded() && lines.size() >= 4) {
    const std::string_view first = trim(lines.front());
    if ((first == "<<EOF" || first == "<<'EOF'" || first == "<<\"EOF\"") && trim(lines.back()).ends_with("EOF")) {
      lines.erase(lines.begin());
      lines.pop_back();
    }
  }
  if (!bounded()) {
    error = lines.empty() || trim(lines.front()) != kBegin ? "Invalid patch: the first line must be '*** Begin Patch'."
                                                          : "Invalid patch: the last line must be '*** End Patch'.";
    error += " " + std::string(kFormat);
    return false;
  }
  const size_t end = lines.size() - 1;
  auto fail = [&](size_t i, const std::string& why) {
    error = "Invalid patch, line " + std::to_string(i + 1) + ": " + why + " " + kFormat;
    return false;
  };
  for (size_t i = 1; i < end;) {
    const std::string& line = lines[i];
    PatchFile f;
    if (starts(line, kAdd)) {
      f.kind = PatchFile::Kind::Add;
      f.path = trim(std::string_view(line).substr(kAdd.size()));
      for (++i; i < end; ++i) {
        if (starts(lines[i], "+")) {
          f.content += lines[i].substr(1) + "\n";
          continue;
        }
        // A blank line the model didn't mark with +, when more of the file follows.
        size_t next = i;
        while (next < end && trim(lines[next]).empty()) ++next;
        if (next == i || next >= end || !starts(lines[next], "+")) break;
        for (; i < next; ++i) f.content += "\n";
        --i;
      }
    } else if (starts(line, kDelete)) {
      f.kind = PatchFile::Kind::Delete;
      f.path = trim(std::string_view(line).substr(kDelete.size()));
      ++i;
    } else if (starts(line, kUpdate)) {
      const size_t header = i;
      f.path = trim(std::string_view(line).substr(kUpdate.size()));
      if (++i < end && starts(lines[i], kMove)) f.move_to = trim(std::string_view(lines[i++]).substr(kMove.size()));
      PatchChunk* chunk = nullptr;
      for (; i < end && !is_file_header(lines[i]); ++i) {
        const std::string& l = lines[i];
        if (trim(l) == kEndOfFile) {
          if (!chunk) return fail(i, "'*** End of File' before any change.");
          chunk->end_of_file = true;
          continue;
        }
        if (l == "@@" || starts(l, "@@ ")) {
          chunk = &f.chunks.emplace_back();
          if (l.size() > 3 && !unified_header(l)) chunk->context = l.substr(3);
          continue;
        }
        if (!chunk) chunk = &f.chunks.emplace_back();  // the first section may leave out its @@
        if (chunk->end_of_file) return fail(i, "a change after '*** End of File'; start another section with '@@'.");
        const char kind = l.empty() ? ' ' : l[0];
        const std::string rest = l.empty() ? "" : l.substr(1);
        if (kind == ' ') {
          chunk->context_at.emplace_back(chunk->old_lines.size(), chunk->new_lines.size());
          chunk->old_lines.push_back(rest);
          chunk->new_lines.push_back(rest);
        } else if (kind == '-') {
          chunk->old_lines.push_back(rest);
        } else if (kind == '+') {
          chunk->new_lines.push_back(rest);
        } else {
          return fail(i, "'" + clip(l) + "' in the changes to " + f.path + " doesn't start with ' ', '-', '+' or '@@'.");
        }
      }
      const bool changes = std::any_of(f.chunks.begin(), f.chunks.end(),
                                       [](const PatchChunk& c) { return c.old_lines != c.new_lines; });
      if (!changes && f.move_to.empty()) return fail(header, "the Update File section for " + f.path + " changes nothing.");
    } else if (trim(line).empty()) {
      ++i;
      continue;
    } else {
      return fail(i, "expected '*** Add File:', '*** Delete File:' or '*** Update File:', not '" + clip(line) + "'.");
    }
    if (f.path.empty()) return fail(i - 1, "a file without a path.");
    files.push_back(std::move(f));
  }
  return true;
}

bool apply_chunks(const std::string& original, const std::vector<PatchChunk>& chunks, const std::string& path,
                  std::string& out, std::string& error) {
  const bool crlf = original.find("\r\n") != std::string::npos;
  const bool ends_with_newline = original.empty() || original.back() == '\n';
  std::vector<std::string> lines = original.empty() ? std::vector<std::string>{} : split_lines(original);
  if (!original.empty() && original.back() == '\n') lines.pop_back();

  using Replacement = std::tuple<size_t, size_t, std::vector<std::string>>;  // start, how many lines, new lines
  std::vector<Replacement> replacements;
  size_t at = 0;
  for (const PatchChunk& c : chunks) {
    if (!c.context.empty()) {
      const auto found = seek(lines, {c.context}, at, false);
      if (!found) {
        error = "Not applied: can't find the line '" + clip(c.context) + "' (after '@@') in " + path +
                (at ? " after line " + std::to_string(at) : "") + ". Re-read the file and retry.";
        return false;
      }
      at = *found + 1;
    }
    if (c.old_lines.empty()) {  // only additions: after the @@ line, else at the end
      replacements.emplace_back(c.context.empty() || c.end_of_file ? lines.size() : at, 0, c.new_lines);
      continue;
    }
    std::vector<std::string> pattern = c.old_lines, replacement = c.new_lines;
    auto found = seek(lines, pattern, at, c.end_of_file);
    // The @@ line given again as the first unchanged line.
    if (!found && !c.context.empty() && at > 0) found = seek(lines, pattern, at - 1, c.end_of_file);
    if (!found && pattern.back().empty()) {  // a blank last line the file doesn't have
      pattern.pop_back();
      if (!replacement.empty() && replacement.back().empty()) replacement.pop_back();
      found = seek(lines, pattern, at, c.end_of_file);
    }
    if (!found) {
      std::string shown;
      for (size_t k = 0; k < c.old_lines.size() && k < 12; ++k) shown += "\n" + clip(c.old_lines[k], 200);
      if (c.old_lines.size() > 12) shown += "\n…";
      error = "Not applied: can't find these lines in " + path + ":" + shown +
              "\nUnchanged (' ') and removed ('-') lines must match the file. Re-read it and retry. No file was changed.";
      return false;
    }
    // Unchanged lines stay as they are in the file, even if they only matched loosely.
    size_t old_from = 0, new_from = 0;
    for (const auto& [old_at, new_at] : c.context_at) {
      if (old_at >= pattern.size() || new_at >= replacement.size()) break;
      if (old_from != old_at || new_from != new_at)
        replacements.emplace_back(*found + old_from, old_at - old_from,
                                  std::vector<std::string>(replacement.begin() + new_from, replacement.begin() + new_at));
      old_from = old_at + 1;
      new_from = new_at + 1;
    }
    if (old_from != pattern.size() || new_from != replacement.size())
      replacements.emplace_back(*found + old_from, pattern.size() - old_from,
                                std::vector<std::string>(replacement.begin() + new_from, replacement.end()));
    at = *found + pattern.size();
  }
  std::stable_sort(replacements.begin(), replacements.end(),
                   [](const Replacement& a, const Replacement& b) { return std::get<0>(a) < std::get<0>(b); });
  for (auto it = replacements.rbegin(); it != replacements.rend(); ++it) {
    const auto& [start, count, with] = *it;
    lines.erase(lines.begin() + static_cast<long>(start), lines.begin() + static_cast<long>(start + count));
    lines.insert(lines.begin() + static_cast<long>(start), with.begin(), with.end());
  }
  const std::string eol = crlf ? "\r\n" : "\n";
  out.clear();
  for (size_t i = 0; i < lines.size(); ++i) {
    out += lines[i];
    if (i + 1 < lines.size() || ends_with_newline) out += eol;
  }
  return true;
}

const std::string& patch_text(const json::Value& input) {
  const json::Value* v = input.find("patch");
  if (!v || !v->is_string()) v = input.find("input");
  static const std::string none;
  return v && v->is_string() ? v->as_str() : none;
}

std::vector<std::string> patch_paths(const json::Value& input) {
  std::vector<PatchFile> files;
  std::string error;
  std::vector<std::string> out;
  if (!parse_patch(patch_text(input), files, error)) return out;
  for (const PatchFile& f : files) {
    out.push_back(f.path);
    if (!f.move_to.empty()) out.push_back(f.move_to);
  }
  return out;
}

std::vector<std::string> patch_added_paths(const json::Value& input) {
  std::vector<PatchFile> files;
  std::string error;
  std::vector<std::string> out;
  if (!parse_patch(patch_text(input), files, error)) return out;
  for (const PatchFile& f : files)
    if (f.kind == PatchFile::Kind::Add) out.push_back(f.path);
  return out;
}

std::vector<PatchPreview> patch_previews(const json::Value& input, const std::string& cwd) {
  std::vector<PatchFile> files;
  std::string error;
  std::vector<PatchPreview> out;
  if (!parse_patch(patch_text(input), files, error)) return out;
  const ToolContext ctx{cwd, nullptr};
  for (const PatchFile& f : files) {
    PatchPreview p;
    const std::string from = resolve_tool_path(ctx, f.path);
    p.path = f.move_to.empty() ? from : resolve_tool_path(ctx, f.move_to);
    if (p.path != from) p.moved_from = from;
    p.exists = current_text(from, p.before);
    p.deleted = f.kind == PatchFile::Kind::Delete;
    if (f.kind == PatchFile::Kind::Add) p.after = f.content;
    else if (f.kind == PatchFile::Kind::Update)
      p.applies = p.exists && apply_chunks(p.before, f.chunks, f.path, p.after, error);
    else p.applies = p.exists;
    out.push_back(std::move(p));
  }
  return out;
}

std::vector<DiffLine> patch_details(const json::Value& input, const std::string& cwd) {
  const auto previews = patch_previews(input, cwd);
  if (previews.empty()) return {{'~', "(a patch that doesn't parse, so nothing will change)"}};
  std::vector<DiffLine> out;
  for (const PatchPreview& p : previews) {
    if (p.deleted) {
      out.push_back({'~', p.path + " (deleted)"});
      continue;
    }
    out.push_back({'~', (p.moved_from.empty() ? "" : p.moved_from + " -> ") + p.path +
                            (p.applies ? "" : " (doesn't match the file as it is, so nothing will change)")});
    if (!p.applies) continue;
    const auto diff = line_diff(p.exists ? p.before : "", p.after);
    out.insert(out.end(), diff.begin(), diff.end());
  }
  return out;
}

ToolResult apply_patch(const json::Value& input, const ToolContext& ctx) {
  const std::string& text = patch_text(input);
  if (text.empty()) return {"missing required parameter: patch", true};
  std::vector<PatchFile> files;
  std::string error;
  if (!parse_patch(text, files, error)) return {error, true};
  if (files.empty()) return {"Not applied: the patch changes no files.", true};

  // Work out every file's new content before writing any.
  struct Step {
    const PatchFile* file;
    std::string from, to, after, digest;
    FileStamp stamp;
  };
  std::vector<Step> steps;
  std::set<std::string> named;
  for (const PatchFile& f : files) {
    Step s{&f, resolve_tool_path(ctx, f.path), "", "", "", {}};
    s.to = f.move_to.empty() ? s.from : resolve_tool_path(ctx, f.move_to);
    if (!named.insert(s.from).second || (s.to != s.from && !named.insert(s.to).second))
      return {"Not applied: the patch names " + f.path + (f.move_to.empty() ? "" : " or " + f.move_to) +
                  " twice. Put all changes to a file in one section.", true};
    std::error_code same_ec;
    for (const Step& earlier : steps)
      for (const std::string& p : {s.from, s.to})
        if (fs::equivalent(p, earlier.from, same_ec) || fs::equivalent(p, earlier.to, same_ec))
          return {"Not applied: " + f.path + " is the same file as " + earlier.file->path +
                      ". Put all changes to a file in one section.", true};
    s.stamp = stamp_of(s.from);
    std::string before;
    if (f.kind == PatchFile::Kind::Add) {
      s.after = f.content;
    } else if (!read_all(s.from, before, error)) {
      return {"Not applied: can't " + std::string(f.kind == PatchFile::Kind::Delete ? "delete " : "update ") + f.path +
                  ": " + error + ". No file was changed.", true};
    } else if (f.kind == PatchFile::Kind::Update && !apply_chunks(before, f.chunks, f.path, s.after, error)) {
      return {error, true};
    }
    s.digest = sha256(before);
    std::error_code ec;
    if (s.to != s.from && fs::exists(s.to, ec))
      return {"Not applied: can't move " + f.path + " to " + f.move_to + ", which already exists. No file was changed.", true};
    steps.push_back(std::move(s));
  }
  if (ctx.before_replace)
    if (std::string no = ctx.before_replace(); !no.empty()) return {no, true};

  ToolResult result;
  std::string done;
  auto stopped = [&](const Step& s, const std::string& why) {
    result.is_error = true;
    result.text = "Stopped at " + s.file->path + ": " + why + "\n" +
                  (done.empty() ? "No file was changed." : "These changes were made before it:" + done);
    return result;
  };
  for (const Step& s : steps) {
    const PatchFile& f = *s.file;
    const bool existed = s.stamp.size >= 0;
    // Nothing may have changed the file since its new content was worked out.
    auto unchanged = [&]() -> std::string {
      if (f.kind == PatchFile::Kind::Add) return existed || stamp_of(s.from).size < 0 ? "" : f.path + " appeared meanwhile.";
      if (stamp_of(s.from) != s.stamp || file_digest(s.from) != s.digest)
        return f.path + " changed while the patch was prepared. Re-read it and retry.";
      return "";
    };
    if (f.kind == PatchFile::Kind::Delete) {
      if (std::string why = unchanged(); !why.empty()) return stopped(s, why);
      std::error_code ec;
      if (!fs::remove(s.from, ec)) return stopped(s, "can't delete it: " + (ec ? ec.message() : "it's gone"));
      result.changes.push_back({s.from, "", false, true});
      done += "\nD " + f.path;
      continue;
    }
    if (!write_all(s.to, s.after, error, unchanged)) return stopped(s, error);
    result.changes.push_back({s.to, sha256(s.after), f.kind == PatchFile::Kind::Add, false});
    if (s.to != s.from) {
      std::error_code ec;
      fs::remove(s.from, ec);
      result.changes.push_back({s.from, "", false, true});
      done += "\nM " + f.path + " -> " + f.move_to;
    } else {
      done += std::string(f.kind == PatchFile::Kind::Add ? "\nA " : "\nM ") + f.path;
    }
    done += " (" + lines_text(s.after) + ")";
  }
  result.text = "Applied the patch:" + done;
  if (result.changes.size() == 1) result.file_digest = result.changes[0].digest;
  return result;
}

}  // namespace ax
