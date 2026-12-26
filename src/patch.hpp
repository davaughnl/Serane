// apply_patch: many file changes in one tool call, in the patch format OpenAI's Codex uses
// (codex-rs/apply-patch). One call can add, delete, update and move any number of files, which
// saves a model round trip per file. Every change is worked out before any file is written.
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "diff.hpp"
#include "json.hpp"
#include "tools.hpp"

namespace ax {

// One "@@" section of an Update File: lines to find (old_lines) and what replaces them (new_lines).
struct PatchChunk {
  std::string context;  // from "@@ <line>": a line to find first, before old_lines
  std::vector<std::string> old_lines, new_lines;
  // (index in old_lines, index in new_lines) of each unchanged line, kept from the file as it is.
  std::vector<std::pair<size_t, size_t>> context_at;
  bool end_of_file = false;  // "*** End of File": old_lines end the file
};

struct PatchFile {
  enum class Kind { Add, Delete, Update };
  Kind kind = Kind::Update;
  std::string path, move_to;  // as written in the patch
  std::string content;        // Add: the whole file
  std::vector<PatchChunk> chunks;
};

// Parses a patch, also one wrapped in a <<'EOF' heredoc. Says why not in `error`, with the line.
bool parse_patch(const std::string& text, std::vector<PatchFile>& files, std::string& error);
// `original` with chunks applied, keeping its line endings. Lines are found as Codex does: exactly,
// then ignoring trailing whitespace, then surrounding whitespace, then typographic punctuation.
bool apply_chunks(const std::string& original, const std::vector<PatchChunk>& chunks, const std::string& path,
                  std::string& out, std::string& error);

// The patch text of an apply_patch call ("patch", or "input" as Codex names it).
const std::string& patch_text(const json::Value& input);
// Every path an apply_patch call names, move targets included, as written; empty if it doesn't parse.
std::vector<std::string> patch_paths(const json::Value& input);
// Paths of the files an apply_patch call adds, which must not replace one the model hasn't read.
std::vector<std::string> patch_added_paths(const json::Value& input);

// One file of an apply_patch call as it would be: absolute paths, and its text before and after.
struct PatchPreview {
  std::string path, moved_from;  // moved_from: the old path of a moved file
  std::string before, after;
  bool exists = false;   // there is a file at path (moved_from for a move) now
  bool deleted = false;
  bool applies = true;   // false if the changes don't match the file as it is
};
std::vector<PatchPreview> patch_previews(const json::Value& input, const std::string& cwd);
// What an apply_patch call would change, file by file, for approvals and the UI.
std::vector<DiffLine> patch_details(const json::Value& input, const std::string& cwd);

ToolResult apply_patch(const json::Value& input, const ToolContext& ctx);

}  // namespace ax
