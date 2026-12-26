#include "patch.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <optional>
#include <set>

#include "digest.hpp"
#include "file_io.hpp"
#include "util.hpp"
#include "workspace.hpp"

namespace fs = std::filesystem;

namespace ax {

namespace {

constexpr std::string_view kBegin = "*** Begin Patch", kEnd = "*** End Patch", kAdd = "*** Add File: ",
                           kDelete = "*** Delete File: ", kUpdate = "*** Update File: ", kMove = "*** Move to: ",
                           kEndOfFile = "*** End of File";

constexpr const char* kSpace = " \t\r\n\f\v";

std::string_view trim(std::string_view s) { return trimmed_view(s, kSpace); }

std::string_view trim_end(std::string_view s) { return s.substr(0, s.find_last_not_of(kSpace) + 1); }

std::vector<std::string> split_lines(std::string_view text) {
  std::vector<std::string> out;
  for (;;) {
    const size_t nl = text.find('\n');
    std::string_view line = text.substr(0, nl);
    if (line.ends_with('\r')) line.remove_suffix(1);
    out.emplace_back(line);
    if (nl == std::string_view::npos) return out;
    text.remove_prefix(nl + 1);
  }
}

std::string clip(std::string_view s, size_t max = 120) {
  return s.size() <= max ? std::string(s) : std::string(s.substr(0, max)) + "…";
}

// ---- Reading the patch ----

const char* kFormat =
    "The patch must start with '*** Begin Patch' and end with '*** End Patch'. Each file starts with "
    "'*** Add File: <path>' (then every line starts with +), '*** Delete File: <path>', or "
    "'*** Update File: <path>' (optionally '*** Move to: <path>'), then sections that start with '@@' or "
    "'@@ <a line to find first>', with lines starting with ' ' (unchanged), '-' (removed) or '+' (added).";

// "@@ -12,5 +12,6 @@ ...": a unified diff's line numbers, not a line of the file.
bool unified_header(std::string_view line) {
  size_t i = 3;
  auto range = [&](char sign) {
    if (i >= line.size() || line[i] != sign) return false;
    const size_t digits = ++i;
    i = std::min(line.find_first_not_of("0123456789,", digits), line.size());
    return i > digits;
  };
  if (!range('-') || i >= line.size() || line[i++] != ' ' || !range('+')) return false;
  return i == line.size() || line.substr(i, 3) == " @@";
}

bool is_file_header(std::string_view line) {
  return line.starts_with(kAdd) || line.starts_with(kDelete) || line.starts_with(kUpdate) || trim(line) == kEnd;
}

// The lines between "*** Begin Patch" and "*** End Patch", read one file at a time.
class PatchReader {
 public:
  explicit PatchReader(std::string_view text) : lines_(split_lines(trim(text))) { strip_heredoc(); }

  bool read(std::vector<PatchFile>& files, std::string& error) {
    if (!bounded()) {
      error = lines_.empty() || trim(lines_.front()) != kBegin
                  ? "Invalid patch: the first line must be '*** Begin Patch'."
                  : "Invalid patch: the last line must be '*** End Patch'.";
      error += " " + std::string(kFormat);
      return false;
    }
    end_ = lines_.size() - 1;
    for (at_ = 1; at_ < end_;) {
      if (!next_file(files)) {
        error = error_;
        return false;
      }
    }
    return true;
  }

 private:
  bool bounded() const {
    return lines_.size() >= 2 && trim(lines_.front()) == kBegin && trim(lines_.back()) == kEnd;
  }

  void strip_heredoc() {
    if (bounded() || lines_.size() < 4) return;
    const std::string_view first = trim(lines_.front());
    const bool opens = first == "<<EOF" || first == "<<'EOF'" || first == "<<\"EOF\"";
    if (!opens || !trim(lines_.back()).ends_with("EOF")) return;
    lines_.erase(lines_.begin());
    lines_.pop_back();
  }

  bool fail(size_t line, const std::string& why) {
    error_ = "Invalid patch, line " + std::to_string(line + 1) + ": " + why + " " + kFormat;
    return false;
  }

  // Whether the current line is `header`; if so, what follows it, and on to the next line.
  bool take(std::string_view header, std::string& rest) {
    if (!lines_[at_].starts_with(header)) return false;
    rest = trim(std::string_view(lines_[at_]).substr(header.size()));
    ++at_;
    return true;
  }

  bool next_file(std::vector<PatchFile>& files) {
    PatchFile f;
    const size_t header = at_;
    if (take(kAdd, f.path)) {
      f.kind = PatchFile::Kind::Add;
      added_lines(f.content);
    } else if (take(kDelete, f.path)) {
      f.kind = PatchFile::Kind::Delete;
    } else if (take(kUpdate, f.path)) {
      if (at_ < end_) take(kMove, f.move_to);
      if (!sections(f)) return false;
      const bool changes = std::any_of(f.chunks.begin(), f.chunks.end(),
                                       [](const PatchChunk& c) { return c.old_lines != c.new_lines; });
      if (!changes && f.move_to.empty()) return fail(header, "the Update File section for " + f.path + " changes nothing.");
    } else if (trim(lines_[at_]).empty()) {
      ++at_;
      return true;
    } else {
      return fail(at_, "expected '*** Add File:', '*** Delete File:' or '*** Update File:', not '" + clip(lines_[at_]) +
                           "'.");
    }
    if (f.path.empty()) return fail(at_ - 1, "a file without a path.");
    files.push_back(std::move(f));
    return true;
  }

  void added_lines(std::string& content) {
    while (at_ < end_) {
      if (lines_[at_].starts_with("+")) {
        content += lines_[at_++].substr(1) + "\n";
        continue;
      }
      // A blank line the model didn't mark with +, when more of the file follows.
      size_t next = at_;
      while (next < end_ && trim(lines_[next]).empty()) ++next;
      if (next == at_ || next >= end_ || !lines_[next].starts_with("+")) return;
      content.append(next - at_, '\n');
      at_ = next;
    }
  }

  // The "@@" sections of an Update File.
  bool sections(PatchFile& f) {
    PatchChunk* chunk = nullptr;
    for (; at_ < end_ && !is_file_header(lines_[at_]); ++at_) {
      const std::string& line = lines_[at_];
      if (trim(line) == kEndOfFile) {
        if (!chunk) return fail(at_, "'*** End of File' before any change.");
        chunk->end_of_file = true;
      } else if (line == "@@" || line.starts_with("@@ ")) {
        chunk = &f.chunks.emplace_back();
        if (line.size() > 3 && !unified_header(line)) chunk->context = line.substr(3);
      } else {
        if (!chunk) chunk = &f.chunks.emplace_back();  // the first section may leave out its @@
        if (chunk->end_of_file) return fail(at_, "a change after '*** End of File'; start another section with '@@'.");
        if (!change_line(line, *chunk))
          return fail(at_, "'" + clip(line) + "' in the changes to " + f.path + " doesn't start with ' ', '-', '+' or '@@'.");
      }
    }
    return true;
  }

  static bool change_line(const std::string& line, PatchChunk& chunk) {
    const char mark = line.empty() ? ' ' : line.front();
    if (mark != ' ' && mark != '-' && mark != '+') return false;
    const std::string text = line.empty() ? std::string() : line.substr(1);
    if (mark == ' ') chunk.context_at.emplace_back(chunk.old_lines.size(), chunk.new_lines.size());
    if (mark != '+') chunk.old_lines.push_back(text);
    if (mark != '-') chunk.new_lines.push_back(text);
    return true;
  }

  std::vector<std::string> lines_;
  size_t at_ = 0, end_ = 0;
  std::string error_;
};

// ---- Applying sections to a file's lines ----

// The character that starts at s[i], and its length in bytes. Only two and three byte forms are decoded: nothing
// longer is replaced.
std::pair<unsigned, size_t> decode(std::string_view s, size_t i) {
  const unsigned char c = static_cast<unsigned char>(s[i]);
  if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) return {(c & 0x1Fu) << 6 | (s[i + 1] & 0x3F), 2};
  if ((c & 0xF0) == 0xE0 && i + 2 < s.size())
    return {(c & 0x0Fu) << 12 | (s[i + 1] & 0x3F) << 6 | (s[i + 2] & 0x3F), 3};
  return {c, 1};
}

// Typographic dashes, quotes and spaces as their ASCII forms, as Codex's last matching pass does.
std::string normalise(std::string_view s) {
  struct Range {
    unsigned first, last;
    char ascii;
  };
  static constexpr Range kRanges[] = {
      {0x2010, 0x2015, '-'}, {0x2212, 0x2212, '-'}, {0x2018, 0x201B, '\''}, {0x201C, 0x201F, '"'}, {0xA0, 0xA0, ' '},
      {0x2002, 0x200A, ' '}, {0x202F, 0x202F, ' '}, {0x205F, 0x205F, ' '},  {0x3000, 0x3000, ' '},
  };
  s = trim(s);
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    const auto [cp, length] = decode(s, i);
    const auto range = std::find_if(std::begin(kRanges), std::end(kRanges),
                                    [cp = cp](const Range& r) { return cp >= r.first && cp <= r.last; });
    if (range != std::end(kRanges)) out.push_back(range->ascii);
    else out.append(s.substr(i, length));
    i += length;
  }
  return out;
}

bool exactly(const std::string& a, const std::string& b) { return a == b; }
bool but_for_line_ends(const std::string& a, const std::string& b) { return trim_end(a) == trim_end(b); }
bool but_for_margins(const std::string& a, const std::string& b) { return trim(a) == trim(b); }
bool but_for_typography(const std::string& a, const std::string& b) { return normalise(a) == normalise(b); }

// Where pattern starts in lines, at or after `start`; at the end of the file if eof. Tries exact
// matches first, then looser ones.
std::optional<size_t> seek(const std::vector<std::string>& lines, const std::vector<std::string>& pattern, size_t start,
                           bool eof) {
  if (pattern.empty()) return start;
  if (pattern.size() > lines.size()) return std::nullopt;
  const size_t from = eof ? std::max(lines.size() - pattern.size(), start) : start;
  if (from >= lines.size()) return std::nullopt;
  for (const auto same : {exactly, but_for_line_ends, but_for_margins, but_for_typography}) {
    const auto found = std::search(lines.begin() + static_cast<long>(from), lines.end(), pattern.begin(), pattern.end(), same);
    if (found != lines.end()) return static_cast<size_t>(found - lines.begin());
  }
  return std::nullopt;
}

// The number read_file puts before a line, taken off `line`. 0 if it has none.
size_t unnumber(std::string& line) {
  size_t i = 0, n = 0;
  while (i < line.size() && line[i] == ' ') ++i;
  while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i])) && n < 100000000) n = n * 10 + (line[i++] - '0');
  if (!n || i >= line.size() || line[i] != '\t') return 0;
  line.erase(0, i + 1);
  return n;
}

// Some models copy lines into a patch with those numbers. They are taken off only where they count up from the
// number of the very line the rest then matches.
std::optional<size_t> seek_numbered(const std::vector<std::string>& lines, std::vector<std::string>& before,
                                    std::vector<std::string>& after, size_t start, bool eof) {
  std::vector<std::string> bare = before;
  size_t first = 0;
  for (size_t k = 0; k < bare.size(); ++k) {
    const size_t n = unnumber(bare[k]);
    if (k == 0) first = n;
    if (!n || n != first + k) return std::nullopt;
  }
  const auto found = seek(lines, bare, start, eof);
  if (!found || *found + 1 != first) return std::nullopt;
  before = std::move(bare);
  for (std::string& line : after) unnumber(line);
  return found;
}

// Lines [at, at + remove) of the file give way to `insert`.
struct Edit {
  size_t at, remove;
  std::vector<std::string> insert;
};

// Finds each section of one file's changes in turn, and notes what it replaces.
class SectionMatcher {
 public:
  SectionMatcher(const std::vector<std::string>& lines, const std::string& path) : lines_(lines), path_(path) {}

  std::vector<Edit>& edits() { return edits_; }

  bool add(const PatchChunk& c, std::string& error) {
    if (!c.context.empty() && !skip_to(c.context, error)) return false;
    if (c.old_lines.empty()) {  // only additions: after the @@ line, else at the end
      edits_.push_back({c.context.empty() || c.end_of_file ? lines_.size() : after_, 0, c.new_lines});
      return true;
    }
    std::vector<std::string> before = c.old_lines, after = c.new_lines;
    const auto found = find(c, before, after);
    if (!found) {
      error = not_found(c);
      return false;
    }
    replace_changed(c, *found, before.size(), after);
    after_ = *found + before.size();
    return true;
  }

 private:
  bool skip_to(const std::string& context, std::string& error) {
    const auto found = seek(lines_, {context}, after_, false);
    if (!found) {
      error = "Not applied: can't find the line '" + clip(context) + "' (after '@@') in " + path_ +
              (after_ ? " after line " + std::to_string(after_) : "") + ". Re-read the file and retry.";
      return false;
    }
    after_ = *found + 1;
    return true;
  }

  std::optional<size_t> find(const PatchChunk& c, std::vector<std::string>& before, std::vector<std::string>& after) const {
    if (auto found = seek(lines_, before, after_, c.end_of_file)) return found;
    // The @@ line given again as the first unchanged line.
    if (!c.context.empty() && after_ > 0)
      if (auto found = seek(lines_, before, after_ - 1, c.end_of_file)) return found;
    if (auto found = seek_numbered(lines_, before, after, after_, c.end_of_file)) return found;
    if (!before.back().empty()) return std::nullopt;
    before.pop_back();  // a blank last line the file doesn't have
    if (!after.empty() && after.back().empty()) after.pop_back();
    return seek(lines_, before, after_, c.end_of_file);
  }

  std::string not_found(const PatchChunk& c) const {
    std::string shown;
    for (size_t k = 0; k < c.old_lines.size() && k < 12; ++k) shown += "\n" + clip(c.old_lines[k], 200);
    if (c.old_lines.size() > 12) shown += "\n…";
    return "Not applied: can't find these lines in " + path_ + ":" + shown +
           "\nUnchanged (' ') and removed ('-') lines must match the file. Re-read it and retry. No file was changed.";
  }

  // Unchanged lines stay as they are in the file, even if they only matched loosely: only what lies between them
  // is replaced.
  void replace_changed(const PatchChunk& c, size_t found, size_t length, const std::vector<std::string>& after) {
    size_t old_from = 0, new_from = 0;
    auto gap_ends = [&](size_t old_to, size_t new_to) {
      if (old_from != old_to || new_from != new_to)
        edits_.push_back({found + old_from, old_to - old_from,
                          {after.begin() + static_cast<long>(new_from), after.begin() + static_cast<long>(new_to)}});
      old_from = old_to + 1;
      new_from = new_to + 1;
    };
    for (const auto& [old_at, new_at] : c.context_at) {
      if (old_at >= length || new_at >= after.size()) break;
      gap_ends(old_at, new_at);
    }
    gap_ends(length, after.size());
  }

  const std::vector<std::string>& lines_;
  const std::string& path_;
  size_t after_ = 0;  // the next section is looked for from here
  std::vector<Edit> edits_;
};

// The lines with the edits made. Edits don't overlap, and ones at the same place keep their order. `crlf` says
// which lines end in \r\n: kept ones as before, new ones as the line they are put at.
std::vector<std::string> spliced(const std::vector<std::string>& lines, std::vector<Edit>& edits, std::vector<bool>& crlf) {
  std::stable_sort(edits.begin(), edits.end(), [](const Edit& a, const Edit& b) { return a.at < b.at; });
  std::vector<std::string> out;
  std::vector<bool> ends;
  size_t kept = 0;  // lines of the original dealt with
  auto keep_to = [&](size_t to) {
    for (; kept < to; ++kept) out.push_back(lines[kept]), ends.push_back(crlf[kept]);
  };
  for (const Edit& e : edits) {
    keep_to(e.at);
    out.insert(out.end(), e.insert.begin(), e.insert.end());
    ends.insert(ends.end(), e.insert.size(), !crlf.empty() && crlf[std::min(e.at, crlf.size() - 1)]);
    kept += e.remove;
  }
  keep_to(lines.size());
  crlf = std::move(ends);
  return out;
}

// The files of an apply_patch call; none if it doesn't parse.
std::vector<PatchFile> parsed(const json::Value& input) {
  std::vector<PatchFile> files;
  std::string error;
  if (!parse_patch(patch_text(input), files, error)) files.clear();
  return files;
}

// ---- Changing the files ----

// One file's change, worked out and ready to be made.
struct Step {
  const PatchFile* file = nullptr;
  std::string from, to, after, digest;
  FileStamp stamp;

  bool moves() const { return to != from; }

  // "" while nothing has changed the file since its new content was worked out.
  std::string stale() const {
    if (file->kind == PatchFile::Kind::Add)
      return stamp.size >= 0 || stamp_of(from).size < 0 ? "" : file->path + " appeared meanwhile.";
    if (stamp_of(from) != stamp || file_digest(from) != digest)
      return file->path + " changed while the patch was prepared. Re-read it and retry.";
    return "";
  }

  // Deletes, writes or moves the file and records it; `done` gets its line of the report.
  bool make(ToolResult& result, std::string& done, std::string& why) const {
    if (file->kind == PatchFile::Kind::Delete) {
      if (why = stale(); !why.empty()) return false;
      std::error_code ec;
      if (!fs::remove(from, ec)) {
        why = "can't delete it: " + (ec ? ec.message() : "it's gone");
        return false;
      }
      result.changes.push_back({from, "", false, true});
      done += "\nD " + file->path;
      return true;
    }
    const bool added = file->kind == PatchFile::Kind::Add;
    if (!write_all(to, after, why, [this] { return stale(); })) return false;
    if (moves()) {
      std::error_code ec;
      fs::permissions(to, fs::status(from, ec).permissions(), ec);  // a moved script stays executable
      if (!fs::remove(from, ec) && ec) {
        why = "can't move it: " + ec.message();
        fs::remove(to, ec);  // it wasn't there before
        return false;
      }
    }
    result.changes.push_back({to, sha256(after), added, false});
    if (moves()) {
      result.changes.push_back({from, "", false, true});
      done += "\nM " + file->path + " -> " + file->move_to;
    } else {
      done += (added ? "\nA " : "\nM ") + file->path;
    }
    done += " (" + lines_text(after) + ")";
    return true;
  }
};

// Every file's new content, worked out before any is written. "" or why nothing can be applied.
std::string plan(const std::vector<PatchFile>& files, const ToolContext& ctx, std::vector<Step>& steps) {
  std::set<std::string> named;
  for (const PatchFile& f : files) {
    Step s;
    s.file = &f;
    s.from = resolve_tool_path(ctx, f.path);
    s.to = f.move_to.empty() ? s.from : resolve_tool_path(ctx, f.move_to);
    if (!named.insert(s.from).second || (s.moves() && !named.insert(s.to).second))
      return "Not applied: the patch names " + f.path + (f.move_to.empty() ? "" : " or " + f.move_to) +
             " twice. Put all changes to a file in one section.";
    std::error_code same_ec;
    for (const Step& earlier : steps)
      for (const std::string& p : {s.from, s.to})
        if (fs::equivalent(p, earlier.from, same_ec) || fs::equivalent(p, earlier.to, same_ec))
          return "Not applied: " + f.path + " is the same file as " + earlier.file->path +
                 ". Put all changes to a file in one section.";
    s.stamp = stamp_of(s.from);
    std::string before, error;
    if (f.kind == PatchFile::Kind::Add) {
      s.after = f.content;
    } else if (!read_all(s.from, before, error)) {
      return "Not applied: can't " + std::string(f.kind == PatchFile::Kind::Delete ? "delete " : "update ") + f.path +
             ": " + error + ". No file was changed.";
    } else if (f.kind == PatchFile::Kind::Update && !apply_chunks(before, f.chunks, f.path, s.after, error)) {
      return error;
    }
    s.digest = sha256(before);
    std::error_code ec;
    if (s.moves() && fs::exists(s.to, ec))
      return "Not applied: can't move " + f.path + " to " + f.move_to + ", which already exists. No file was changed.";
    steps.push_back(std::move(s));
  }
  return "";
}

PatchPreview preview(const PatchFile& f, const ToolContext& ctx) {
  PatchPreview p;
  const std::string from = resolve_tool_path(ctx, f.path);
  p.path = f.move_to.empty() ? from : resolve_tool_path(ctx, f.move_to);
  if (p.path != from) p.moved_from = from;
  p.exists = current_text(from, p.before);
  p.applies = p.exists;
  std::string error;
  switch (f.kind) {
    case PatchFile::Kind::Add:
      p.after = f.content;
      p.applies = true;
      break;
    case PatchFile::Kind::Update:
      p.applies = p.exists && apply_chunks(p.before, f.chunks, f.path, p.after, error);
      break;
    case PatchFile::Kind::Delete: p.deleted = true; break;
  }
  return p;
}

}  // namespace

bool parse_patch(const std::string& text, std::vector<PatchFile>& files, std::string& error) {
  files.clear();
  return PatchReader(text).read(files, error);
}

bool apply_chunks(const std::string& original, const std::vector<PatchChunk>& chunks, const std::string& path,
                  std::string& out, std::string& error) {
  const bool ends_with_newline = original.empty() || original.back() == '\n';
  std::vector<std::string> lines = original.empty() ? std::vector<std::string>{} : split_lines(original);
  if (!original.empty() && ends_with_newline) lines.pop_back();
  std::vector<bool> crlf;
  for (size_t nl = original.find('\n'); nl != std::string::npos; nl = original.find('\n', nl + 1))
    crlf.push_back(nl > 0 && original[nl - 1] == '\r');
  // A last line without a newline ends like the one before it, if lines are added after it.
  if (crlf.size() < lines.size()) crlf.push_back(!crlf.empty() && crlf.back());

  SectionMatcher matcher(lines, path);
  for (const PatchChunk& c : chunks)
    if (!matcher.add(c, error)) return false;

  out.clear();
  const std::vector<std::string> result = spliced(lines, matcher.edits(), crlf);
  for (size_t i = 0; i < result.size(); ++i) {
    out += result[i];
    if (i + 1 < result.size() || ends_with_newline) out += crlf[i] ? "\r\n" : "\n";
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
  std::vector<std::string> out;
  for (const PatchFile& f : parsed(input)) {
    out.push_back(f.path);
    if (!f.move_to.empty()) out.push_back(f.move_to);
  }
  return out;
}

std::vector<std::string> patch_added_paths(const json::Value& input) {
  std::vector<std::string> out;
  for (const PatchFile& f : parsed(input))
    if (f.kind == PatchFile::Kind::Add) out.push_back(f.path);
  return out;
}

std::vector<PatchPreview> patch_previews(const json::Value& input, const std::string& cwd) {
  const ToolContext ctx{cwd, nullptr};
  std::vector<PatchPreview> out;
  for (const PatchFile& f : parsed(input)) out.push_back(preview(f, ctx));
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

  std::vector<Step> steps;
  if (std::string why = plan(files, ctx, steps); !why.empty()) return {why, true};
  if (ctx.before_replace)
    if (std::string no = ctx.before_replace(); !no.empty()) return {no, true};

  ToolResult result;
  std::string done, why;
  for (const Step& s : steps) {
    if (s.make(result, done, why)) continue;
    result.is_error = true;
    result.text = "Stopped at " + s.file->path + ": " + why + "\n" +
                  (done.empty() ? "No file was changed." : "These changes were made before it:" + done);
    return result;
  }
  result.text = "Applied the patch:" + done;
  if (result.changes.size() == 1) result.file_digest = result.changes[0].digest;
  return result;
}

}  // namespace ax
