// Which shell commands only read, or may run without asking.
#include "shell_policy.hpp"
#include "approvals.hpp"
#include "path_policy.hpp"
#include "run_process.hpp"
#include "change_commands.hpp"
#include "danger.hpp"
#include "read_only_commands.hpp"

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

// The items of a brace list that starts at s[open], such as {a.hpp,b.hpp}, and where it ends.
// Only plain lists that bash expands the same way every time: at least one comma, and items made
// of letters, digits and ._/+@:- that don't start with '-'. Ranges such as {1..3}, nesting, quotes,
// $ and globs don't count, and stay hidden words.
bool brace_items(const std::string& s, size_t open, std::vector<std::string>& items, size_t& close) {
  items.assign(1, "");
  for (size_t i = open + 1; i < s.size(); ++i) {
    const char c = s[i];
    if (c == '}') {
      close = i;
      if (items.size() < 2) return false;
      for (const std::string& item : items)
        if (!item.empty() && item[0] == '-') return false;
      return true;
    }
    if (c == ',') items.emplace_back();
    else if (std::isalnum(static_cast<unsigned char>(c)) || std::strchr("._/+@:-", c)) items.back().push_back(c);
    else return false;
  }
  return false;
}

// Words as bash makes them, with plain brace lists expanded: src/{a,b}.cpp is src/a.cpp and src/b.cpp.
std::vector<std::string> split_words(const std::string& s) {
  std::vector<std::string> out;
  std::vector<std::string> cur{""};  // the current word, once for each brace list item so far
  bool in_word = false;  // '' is a word even though it is empty
  char quote = 0;
  auto add = [&](char c) {
    for (std::string& w : cur) w.push_back(c);
  };
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    std::vector<std::string> items;
    size_t close = 0;
    if (quote) {
      if (c == quote) quote = 0;
      else add(c);
    } else if (c == '\'' || c == '"') {
      quote = c;
      in_word = true;
    } else if (c == ' ' || c == '\t') {
      if (in_word) out.insert(out.end(), cur.begin(), cur.end());
      cur.assign(1, "");
      in_word = false;
    } else if (c == '{' && brace_items(s, i, items, close)) {
      std::vector<std::string> next;
      for (const std::string& w : cur)
        for (const std::string& item : items) next.push_back(w + item);
      cur = std::move(next);
      in_word = true;
      i = close;
    } else {
      add(c);
      in_word = true;
    }
  }
  if (in_word) out.insert(out.end(), cur.begin(), cur.end());
  return out;
}

// One command: no pipes, chaining, redirection, substitution, backgrounding, escapes or newlines.
bool is_simple(const std::string& cmd) {
  char quote = 0;
  for (size_t i = 0; i < cmd.size(); ++i) {
    const char c = cmd[i];
    if (c == '\n' || c == '\r' || c == '\0') return false;
    if (quote == '\'') {
      if (c == '\'') quote = 0;
      continue;
    }
    if (c == '\\' || c == '`') return false;
    if (c == '$' && i + 1 < cmd.size() && (cmd[i + 1] == '(' || cmd[i + 1] == '{')) return false;
    if (quote == '"') {
      if (c == '"') quote = 0;
    } else if (c == '\'' || c == '"') {
      quote = c;
    } else if (std::strchr(";&|<>", c)) {
      return false;
    }
  }
  return !quote;
}

// Handles the redirection at cmd[i], which is '>' (or the '&' of "&>"): to /dev/null, or between stdout and
// stderr, so it can't write a file. With `writes`, also to a plain file name, which is added there for the caller
// to check. Takes it out of `cur`, and moves i to its last character.
bool skip_redirect(const std::string& cmd, size_t& i, std::string& cur, std::vector<std::string>* writes) {
  const bool both = cmd[i] == '&';
  size_t j = i + (both ? 2 : 1);
  if (!both) {  // digits are the descriptor only if they are the whole word
    const size_t blank = cur.find_last_of(" \t");
    const size_t start = blank == std::string::npos ? 0 : blank + 1;
    const std::string word = cur.substr(start);
    if (word == "1" || word == "2") cur.resize(start);
    else if (!word.empty() && word.find_first_not_of("0123456789") == std::string::npos) return false;
  }
  if (!both && j + 1 < cmd.size() && cmd[j] == '&' && (cmd[j + 1] == '1' || cmd[j + 1] == '2')) {
    j += 2;
  } else {
    if (j < cmd.size() && cmd[j] == '>') ++j;
    while (j < cmd.size() && (cmd[j] == ' ' || cmd[j] == '\t')) ++j;
    static const std::string null = "/dev/null";
    if (cmd.compare(j, null.size(), null) == 0) {
      j += null.size();
    } else {
      if (!writes) return false;
      // Only plain names: anything bash could expand, and quotes, ask.
      const size_t start = j;
      while (j < cmd.size() && (std::isalnum(static_cast<unsigned char>(cmd[j])) || std::strchr("._/+@%:,=-", cmd[j]))) ++j;
      if (j == start) return false;
      writes->push_back(cmd.substr(start, j - start));
    }
  }
  if (j < cmd.size() && !std::strchr(" \t\n;|&", cmd[j])) return false;  // /dev/null/../x, 2>&1x
  cur.push_back(' ');
  i = j - 1;
  return true;
}

// Splits a command at unquoted | || && ; and newlines, without comments and harmless redirections.
// False if it has anything else that isn't a plain command: substitution, backgrounding, other
// redirections, escapes, or quotes that span lines. Every part has to be checked by itself.
// With `writes`, redirections to files are allowed too, and the files each segment writes are put there.
bool split_commands(const std::string& cmd, std::vector<std::string>& segments,
                    std::vector<std::vector<std::string>>* writes = nullptr) {
  if (cmd.find('\0') != std::string::npos || cmd.find('\r') != std::string::npos) return false;
  segments.clear();
  if (writes) writes->clear();
  char quote = 0;
  std::string cur;
  std::vector<std::string> pending;  // files the current segment writes
  bool lone_write = false;           // a redirection without a command, which empties its file
  auto end_segment = [&] {
    if (cur.find_first_not_of(" \t") != std::string::npos) {
      segments.push_back(cur);
      if (writes) writes->push_back(std::move(pending));
    } else if (!pending.empty()) {
      lone_write = true;
    }
    pending.clear();
    cur.clear();
  };
  for (size_t i = 0; i < cmd.size(); ++i) {
    const char c = cmd[i];
    const char next = i + 1 < cmd.size() ? cmd[i + 1] : '\0';
    if (quote) {
      if (c == '\n') return false;
      if (quote == '"') {
        if (c == '`' || (c == '$' && (next == '(' || next == '{'))) return false;
        // Before any other character, a backslash in double quotes is just a backslash: "a\|b".
        if (c == '\\' && (next == '\0' || std::strchr("$`\"\\\n", next))) return false;
      }
      if (c == quote) quote = 0;
      cur.push_back(c);
    } else if (c == '\\' || c == '`' || c == '<') {
      return false;
    } else if (c == '$' && (next == '(' || next == '{')) {
      return false;
    } else if (c == '#' && (cur.empty() || cur.back() == ' ' || cur.back() == '\t')) {
      while (i + 1 < cmd.size() && cmd[i + 1] != '\n') ++i;
    } else if (c == '>' || (c == '&' && next == '>')) {
      if (!skip_redirect(cmd, i, cur, writes ? &pending : nullptr)) return false;
    } else if (c == ';' || c == '\n') {
      end_segment();
    } else if (c == '|' || (c == '&' && next == '&')) {
      if (next == c) ++i;
      end_segment();
    } else if (c == '&') {
      return false;
    } else {
      if (c == '\'' || c == '"') quote = c;
      cur.push_back(c);
    }
  }
  if (quote) return false;
  end_segment();
  return !segments.empty() && !lone_write;
}

// True when bash could turn part of a command from split_commands() into words this
// parser never sees. `globs` is set if there is any unquoted glob.
bool has_hidden_words(const std::string& cmd, bool& globs) {
  globs = false;
  char quote = 0;
  char word_start = 0;  // first raw character of the current word
  for (size_t i = 0; i < cmd.size(); ++i) {
    char c = cmd[i];
    if (quote == '\'') {
      if (c == quote) quote = 0;
      continue;
    }
    if (quote == '"') {
      if (c == quote) quote = 0;
      // "foo$" is literal, but "$VAR" could become an option and "$[..]" is evaluated.
      else if (c == '$' && (i + 1 >= cmd.size() || !std::strchr("\" |)/", cmd[i + 1]))) return true;
      continue;
    }
    if (c == ' ' || c == '\t') {
      word_start = 0;
      continue;
    }
    // In some locales bash splits words on other blank bytes, such as 0xA0.
    if (static_cast<unsigned char>(c) >= 0x80 || static_cast<unsigned char>(c) < 0x20) return true;
    if (!word_start) word_start = c;
    std::vector<std::string> items;
    size_t close = 0;
    if (c == '{' && brace_items(cmd, i, items, close)) {  // split_words() expands these
      i = close;
      continue;
    }
    if (std::strchr("${()", c)) return true;  // $VAR, $'..', other braces, functions and subshells
    if (c == '\'' || c == '"') {
      quote = c;
    } else if (c == '*' || c == '?' || c == '[') {
      globs = true;
      // The workspace chooses its file names: `*` can expand to --pre=x, but src/*.cpp can't.
      if (!std::isalnum(static_cast<unsigned char>(word_start)) && !std::strchr("._/~", word_start)) return true;
    }
  }
  return false;
}

// Whether a read-only command could show secrets: it prints environment variables
// or names a path that needs approval. Any word could be
// a path, including an option's attached value or the file in git's REV:FILE.
bool may_show_secrets(const std::string& segment, const std::string& cwd, bool globs, const std::string& log_dir,
                      bool outside) {
  static const std::set<std::string> no_files = {"echo", "printf", "basename", "dirname", "date", "which",
                                                 "type", "pwd", "true", "uname", "whoami", "hostname", "tr"};
  auto check = [&](const std::string& word, bool git, size_t literal) {  // `literal`: bytes that can't be a pattern
    const std::string rest = word.substr(literal);
    if (globs && rest.find('[') != std::string::npos) return true;  // bash and glob(3) differ on these
    if (globs && rest.find_first_of("*?") != std::string::npos) {
      std::string pattern;
      for (char c : (word[0] != '/' ? cwd + "/" : "") + word.substr(0, literal)) {
        if (std::strchr("*?[]\\", c)) pattern.push_back('\\');
        pattern.push_back(c);
      }
      pattern += rest;
      glob_t g{};
      const int rc = ::glob(pattern.c_str(), 0, nullptr, &g);
      bool found = rc != 0 && rc != GLOB_NOMATCH;  // couldn't tell: ask
      for (size_t i = 0; rc == 0 && !found && i < static_cast<size_t>(g.gl_pathc); ++i)
        found = sensitive_path(g.gl_pathv[i], cwd, true, log_dir, true, outside);
      globfree(&g);
      if (found) return true;
    }
    return sensitive_path(word, cwd, !git, log_dir, true, outside);
  };
  auto sensitive = [&](const std::string& word, bool git) {
    if (word.empty()) return false;
    if (word[0] == '~') {
      const std::string home = std::getenv("HOME") ? std::getenv("HOME") : "";
      if ((word.size() > 1 && word[1] != '/') || home.empty() || home[0] != '/') return true;  // ~user, ~+ or ~-
      if (check(home + word.substr(1), git, home.size())) return true;
      // If it was quoted, it's a file here that is really called "~".
    }
    return check(word, git, 0);
  };
  const std::vector<std::string> w = split_words(segment);
  if (w.empty()) return false;
  const std::string prog = fs::path(w[0]).filename().string();
  if (no_files.count(prog)) return false;
  const bool git = prog == "git";  // it can also show files that exist only in its history
  for (size_t i = 1; i < w.size(); ++i) {
    const std::string& word = w[i];
    // Both can print environment variables, API keys included; jq filters can also load files.
    if (prog == "jq")
      for (const char* k : {"env", "ENV", "import", "include"})
        if (word.find(k) != std::string::npos) return true;
    if (prog == "ps" && (word.find('E') != std::string::npos ||
                         (word[0] != '-' && word.find('e') != std::string::npos)))
      return true;
    if (sensitive(word, git)) return true;
    if (word.size() > 2 && word[0] == '-' && word[1] != '-' && sensitive(word.substr(2), git)) return true;
    if (size_t eq = word.find('='); eq != std::string::npos && sensitive(word.substr(eq + 1), git)) return true;
    if (size_t colon = word.rfind(':'); git && colon != std::string::npos && sensitive(word.substr(colon + 1), git))
      return true;
  }
  return false;
}

bool uses_git(const std::vector<std::string>& segments) {
  for (const auto& seg : segments) {
    std::vector<std::string> w = split_words(seg);
    if (!w.empty() && fs::path(w[0]).filename() == "git") return true;
  }
  return false;
}

// Repository config keys that cannot make a read-only git command run a program.
// Anything else needs approval. fsmonitor and hooksPath are overridden by git_safe_env().
bool harmless_git_key(const std::string& key) {
  static const std::set<std::string> exact = {
      "core.repositoryformatversion", "core.filemode", "core.bare", "core.logallrefupdates", "core.ignorecase",
      "core.precomposeunicode", "core.symlinks", "core.autocrlf", "core.eol", "core.safecrlf", "core.longpaths",
      "core.hookspath", "core.fsmonitor", "core.untrackedcache", "core.sparsecheckout", "core.sparsecheckoutcone",
      "extensions.objectformat", "extensions.worktreeconfig", "extensions.refstorage", "user.name", "user.email",
      "user.signingkey", "commit.gpgsign", "pull.rebase", "pull.ff", "push.default", "push.autosetupremote",
      "fetch.prune", "init.defaultbranch", "lfs.repositoryformatversion"};
  if (exact.count(key)) return true;
  size_t first = key.find('.'), last = key.rfind('.');
  if (first == std::string::npos || first == last) return false;
  std::string section = key.substr(0, first), name = key.substr(last + 1);
  if (section == "branch") return true;
  static const std::set<std::string> remote = {"url", "pushurl", "fetch", "tagopt", "prune", "gh-resolved"};
  return section == "remote" && remote.count(name) > 0;
}

bool git_repo_is_harmless(const std::string& cwd) {
  const EnvList env = git_safe_env();
  // Listing config and the index runs nothing.
  ProcResult r = run_process({"git", "config", "--list", "--show-scope", "--name-only", "-z"}, cwd, 5000, nullptr, env);
  if (!r.spawn_error.empty() || r.code != 0 || r.dropped) return false;
  bool in_repo = false;
  size_t pos = 0;
  auto next = [&](std::string& out) {
    size_t end = r.output.find('\0', pos);
    if (end == std::string::npos) return false;
    out = r.output.substr(pos, end - pos);
    pos = end + 1;
    return true;
  };
  for (std::string scope, key; next(scope);) {
    if (!next(key)) return false;
    if (scope == "system" || scope == "global" || scope == "command") continue;  // the user's own config
    in_repo = true;
    if (!harmless_git_key(key)) return false;
  }
  if (pos != r.output.size()) return false;
  if (!in_repo) return true;
  // Submodules have their own config, which status and diff would use.
  r = run_process({"git", "ls-files", "--format=%(objectmode)", "--", ":/"}, cwd, 5000, nullptr, env);
  if (r.spawn_error.empty() && r.code == 0) return !r.dropped && r.output.find("160000") == std::string::npos;
  // git before 2.38 (Ubuntu 22.04 ships 2.34) has no --format: look for the mode that starts each --stage entry.
  r = run_process({"git", "ls-files", "--stage", "-z", "--", ":/"}, cwd, 5000, nullptr, env);
  const std::string later = std::string(1, '\0') + "160000 ";
  return r.spawn_error.empty() && r.code == 0 && !r.dropped && r.output.rfind("160000 ", 0) != 0 &&
         r.output.find(later) == std::string::npos;
}

}  // namespace

namespace {
// Whether every word of a development command that could be a path, including an option's attached
// value, stays in cwd once the links that exist are followed. Unlike reads, paths that don't exist
// yet count too: they are what the command makes.
// Relative words are resolved against `dir`, which is root or a folder in it.
bool stays_inside(const std::vector<std::string>& w, const std::string& dir, const std::string& cwd) {
  std::error_code ec;
  const fs::path root = fs::weakly_canonical(cwd.empty() ? fs::current_path() : fs::path(cwd), ec);
  if (ec) return false;
  auto inside = [&](const std::string& word) {
    if (word.empty()) return true;
    if (word[0] == '~') return false;
    const fs::path full = fs::weakly_canonical(word[0] == '/' ? fs::path(word) : fs::path(dir) / word, ec);
    return !ec && std::mismatch(root.begin(), root.end(), full.begin(), full.end()).first == root.end();
  };
  for (size_t i = 0; i < w.size(); ++i) {
    const std::string& word = w[i];
    if (!inside(word)) return false;
    if (word.size() > 2 && word[0] == '-' && word[1] != '-' && !inside(word.substr(2))) return false;
    if (const size_t eq = word.find('='); eq != std::string::npos && !inside(word.substr(eq + 1))) return false;
  }
  return true;
}

// Whether one part of a command only reads. A glob can become several arguments, or a sed script;
// git keeps asking for any glob.
bool read_only_part(const std::vector<std::string>& w, bool globs) {
  const std::string prog = fs::path(w[0]).filename().string();
  if (globs && (prog == "uniq" || prog == "git" || prog == "sed" || prog == "cd")) return false;
  return read_only_segment(w);
}
}  // namespace

bool is_read_only_command(const std::string& cmd) {
  std::vector<std::string> segments;
  if (!split_commands(cmd, segments)) return false;
  for (const auto& seg : segments) {
    bool globs = false;
    if (has_hidden_words(seg, globs)) return false;
    const std::vector<std::string> w = split_words(seg);
    if (w.empty() || !read_only_part(w, globs)) return false;
  }
  return true;
}

namespace {

// NAME=value before a command, or after export. Not variables that make programs load or run something else, and
// only plain values: a path in one must stay in the folder.
bool safe_assignment(const std::string& word, const std::vector<std::string>& dirs, const std::string& root) {
  const size_t eq = word.find('=');
  if (eq == std::string::npos || eq == 0) return false;
  const std::string name = word.substr(0, eq), value = word.substr(eq + 1);
  if (!(std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_')) return false;
  for (char c : name)
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') return false;
  static const std::set<std::string> exact = {"PATH", "ENV", "IFS", "CDPATH", "HOME", "PROMPT_COMMAND", "PS4", "SHELLOPTS",
                                              "TMPDIR", "NODE_OPTIONS", "NODE_PATH", "RUSTC", "MAKEFLAGS", "MAKEFILES"};
  if (exact.count(name)) return false;
  for (const char* prefix : {"LD_", "DYLD_", "GIT_", "BASH_", "NPM_CONFIG_", "npm_config_", "CARGO_", "PYTHON", "PERL",
                             "RUBY", "ZDOTDIR", "BUNDLE_", "GEM_"})
    if (name.rfind(prefix, 0) == 0) return false;
  for (const char* suffix : {"EDITOR", "PAGER", "SHELL", "RUNNER", "WRAPPER", "_COMMAND", "_CMD", "_HOOK"})
    if (name.size() >= std::strlen(suffix) && name.compare(name.size() - std::strlen(suffix), std::string::npos, suffix) == 0)
      return false;
  if (value.find_first_of(" \t") != std::string::npos) return false;
  if (value.find('/') == std::string::npos) return true;
  std::error_code ec;
  const fs::path r = fs::weakly_canonical(root, ec);
  for (const std::string& dir : dirs) {
    const fs::path full = fs::weakly_canonical(value[0] == '/' ? fs::path(value) : fs::path(dir) / value, ec);
    if (ec || std::mismatch(r.begin(), r.end(), full.begin(), full.end()).first != r.end()) return false;
  }
  return true;
}

// Where `cd` with these words goes from each folder, if every one is in root. A relative name may depend on
// CDPATH, so it only counts without one, or when it starts with ./ or ../.
// With `chained`, every part is joined by &&, so what follows a cd only runs once it has happened.
bool cd_targets(const std::vector<std::string>& w, std::vector<std::string>& dirs, const std::string& root, bool chained) {
  if (w.size() != 2 || w[1].empty() || w[1][0] == '-' || w[1][0] == '~') return false;
  const char* cdpath = std::getenv("CDPATH");
  const bool explicit_path = w[1][0] == '/' || w[1].rfind("./", 0) == 0 || w[1].rfind("../", 0) == 0 || w[1] == "..";
  if (cdpath && *cdpath && !explicit_path) return false;
  std::error_code ec;
  const fs::path r = fs::canonical(root, ec);
  if (ec) return false;
  // Otherwise where it was counts too, in case the cd didn't happen (`cd x || true`, `cd x; y`, a pipe).
  std::vector<std::string> next = chained ? std::vector<std::string>{} : dirs;
  for (const std::string& dir : dirs) {
    const fs::path to = fs::canonical(w[1][0] == '/' ? fs::path(w[1]) : fs::path(dir) / w[1], ec);
    if (ec || std::mismatch(r.begin(), r.end(), to.begin(), to.end()).first != r.end()) return false;
    if (std::find(next.begin(), next.end(), to.string()) == next.end()) next.push_back(to.string());
  }
  if (next.size() > 8) return false;
  dirs = std::move(next);
  return true;
}

// Whether the parts of a command are joined only by && (no |, ||, ;, & or newlines outside quotes).
bool only_and_chain(const std::string& cmd) {
  char quote = 0;
  for (size_t i = 0; i < cmd.size(); ++i) {
    const char c = cmd[i];
    if (quote) {
      if (c == quote) quote = 0;
    } else if (c == '\'' || c == '"') {
      quote = c;
    } else if (c == '&' && i + 1 < cmd.size() && cmd[i + 1] == '&') {
      ++i;
    } else if (c == '&' && i + 1 < cmd.size() && cmd[i + 1] == '>') {
      ++i;  // &> is a redirection
    } else if (c == '&' && i > 0 && cmd[i - 1] == '>') {
      // 2>&1
    } else if (std::strchr("|;&\n", c)) {
      return false;
    }
  }
  return true;
}

// Whether a file a redirection writes may be written without asking: an ordinary file in root, or a temporary one.
bool redirect_ok(const std::string& target, const std::vector<std::string>& dirs, const std::string& root) {
  for (const std::string& dir : dirs) {
    const std::string full = target[0] == '/' ? target : dir + "/" + target;
    // A temporary file only when named as one, not reached with ../ from a folder that happens to be in /tmp.
    if (!(target[0] == '/' && temp_path(target)) && !ordinary_write(full, root)) return false;
  }
  return true;
}

}  // namespace

bool can_auto_run(const std::string& cmd, const std::string& cwd, const std::string& log_dir, const AutoPolicy& policy) {
  const bool changes = policy.dev && policy.edits;  // development work and file changes in cwd, which undo covers
  std::vector<std::string> segments;
  std::vector<std::vector<std::string>> writes;
  if (!split_commands(cmd, segments, changes ? &writes : nullptr)) return false;
  std::error_code ec;
  const std::string root = fs::canonical(cwd.empty() ? fs::current_path() : fs::path(cwd), ec).string();
  if (ec) return false;
  std::vector<std::string> dirs = {root};  // where each part may run, after the cds before it
  const bool chained = only_and_chain(cmd);
  for (size_t k = 0; k < segments.size(); ++k) {
    const std::string& seg = segments[k];
    bool globs = false;
    if (has_hidden_words(seg, globs)) return false;
    std::vector<std::string> w = split_words(seg);
    if (w.empty()) return false;
    // Variables for this command, or with export for the rest.
    const bool exported = w[0] == "export";
    size_t first = exported ? 1 : 0;
    while (first < w.size() && w[first].find('=') != std::string::npos && w[first][0] != '-' &&
           w[first].find('/') > w[first].find('='))
      if (!changes || !safe_assignment(w[first++], dirs, root)) return false;
    if (exported && first != w.size()) return false;
    w.erase(w.begin(), w.begin() + static_cast<long>(first));
    if (w.empty()) {
      if (first == 0) return false;
      continue;
    }
    if (!writes.empty())
      for (const std::string& target : writes[k])
        if (!redirect_ok(target, dirs, root)) return false;
    if (read_only_part(w, globs)) {
      if (w[0] == "cd") {
        if (!cd_targets(w, dirs, root, chained)) return false;
        continue;
      }
      for (const std::string& dir : dirs)
        if (may_show_secrets(seg, dir, globs, log_dir, policy.outside)) return false;
      continue;
    }
    // Changes, which undo can put back, stay in cwd, whatever reads may do.
    if (!changes) return false;
    if (workspace_change(w, dirs, root)) continue;
    if (!dev_command(w)) return false;
    for (const std::string& dir : dirs)
      if (!stays_inside(w, dir, root) || may_show_secrets(seg, dir, globs, log_dir, false)) return false;
  }
  return !uses_git(segments) || git_repo_is_harmless(cwd);
}

EnvList git_safe_env() {
  const char* count = std::getenv("GIT_CONFIG_COUNT");  // keep any settings the user passes this way
  int n = count ? std::atoi(count) : 0;
  if (n < 0) n = 0;
  auto idx = [](const char* prefix, int i) { return prefix + std::to_string(i); };
  return {{"GIT_OPTIONAL_LOCKS", "0"},
          {"GIT_NO_LAZY_FETCH", "1"},
          {"GIT_ALLOW_PROTOCOL", "none"},
          {"GIT_CONFIG_COUNT", std::to_string(n + 2)},
          {idx("GIT_CONFIG_KEY_", n), "core.fsmonitor"},
          {idx("GIT_CONFIG_VALUE_", n), "false"},
          {idx("GIT_CONFIG_KEY_", n + 1), "core.hooksPath"},
          {idx("GIT_CONFIG_VALUE_", n + 1), "/dev/null"}};
}

std::string bash_always_key(const std::string& cmd) {
  if (cmd.find_first_not_of(" \t\r\n") == std::string::npos) return "";
  if (!dangerous_reason(cmd).empty()) return "";  // asks every time
  // Other programs' arguments can run code (`bash -c`, `npm test --script-shell`,
  // `go test -exec`) or do far more (`rm -rf`), so only the exact command is remembered.
  bool globs = false;
  std::vector<std::string> w = split_words(cmd);
  if (is_simple(cmd) && w.size() > 1 && w[0] == "git" && (w[1] == "add" || w[1] == "commit") && !has_hidden_words(cmd, globs))
    return "bash:git " + w[1];
  return "bash=" + cmd;
}

}  // namespace ax
