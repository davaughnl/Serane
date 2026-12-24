// @ mentions: a prompt can name files or folders as @path (or @"a path with spaces"). What they hold is
// sent with the prompt, so the model doesn't have to read them first. Interfaces use rank_paths()
// to offer paths as the user types one.
#pragma once

#include <string>
#include <vector>

namespace ax {

struct Mention {
  std::string rel;   // as written, relative to the folder (or absolute)
  std::string path;  // absolute
  bool dir = false;
};

// The @paths in text that name a file or folder that exists, each once, in order. An @ counts only at
// the start or after a space or an opening bracket, so email addresses and decorators aren't mentions.
std::vector<Mention> find_mentions(const std::string& text, const std::string& cwd);

// What the mentioned files and folders hold, for the model: their text (cut short when long), a folder's
// listing, or why one isn't included. Empty if there are none.
std::string describe_mentions(const std::vector<Mention>& mentions);

// The @word the cursor is in or just after, if any: where its @ is, and what follows it up to the cursor.
struct Partial {
  size_t at = std::string::npos, end = 0;  // the @, and the end of the word
  std::string query;
  bool found() const { return at != std::string::npos; }
};
Partial partial_mention(const std::string& text, size_t cursor);

// How to write path after an @: quoted if it has a space.
std::string mention_text(const std::string& path);

// The best of `paths` (files, relative to the folder) for what has been typed, best first, with the
// folders they're in as well. Matches the name first, then the whole path, then letters in order.
std::vector<std::string> rank_paths(const std::vector<std::string>& paths, const std::string& query, size_t max);

}  // namespace ax
