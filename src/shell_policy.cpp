#include "shell_policy.hpp"
#include "approvals.hpp"
#include "change_commands.hpp"
#include "danger.hpp"
#include "path_policy.hpp"
#include "read_only_commands.hpp"
#include "run_process.hpp"
#include "util.hpp"

#include <glob.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace ax {

namespace {

// ---- reading a command line the way bash does ----

// Follows single and double quotes, for scans that only care about what is outside them.
class Quotes {
 public:
  // True when c is a quote mark or part of a quoted string.
  bool take(char c) {
    if (open_) {
      if (c == open_) open_ = 0;
      return true;
    }
    if (c != '\'' && c != '"') return false;
    open_ = c;
    return true;
  }
  char open() const { return open_; }

 private:
  char open_ = 0;
};

bool is_blank(char c) { return c == ' ' || c == '\t'; }

bool alnum_or(char c, const char* extra) {
  return std::isalnum(static_cast<unsigned char>(c)) || (c && std::strchr(extra, c));
}

struct BraceList {
  std::vector<std::string> items;
  size_t close = 0;
};

// The items of a brace list that starts at s[open], such as {a.hpp,b.hpp}, and where it ends.
// Only plain lists that bash expands the same way every time: at least one comma, and items made
// of letters, digits and ._/+@:- that don't start with '-'. Ranges such as {1..3}, nesting, quotes,
// $ and globs don't count, and stay hidden words.
std::optional<BraceList> brace_list(const std::string& s, size_t open) {
  BraceList list{{""}};
  for (size_t i = open + 1; i < s.size(); ++i) {
    const char c = s[i];
    if (c == ',') {
      list.items.emplace_back();
    } else if (alnum_or(c, "._/+@:-")) {
      list.items.back().push_back(c);
    } else {
      const bool option = std::any_of(list.items.begin(), list.items.end(),
                                      [](const std::string& item) { return item.starts_with('-'); });
      if (c != '}' || list.items.size() < 2 || option) return std::nullopt;
      list.close = i;
      return list;
    }
  }
  return std::nullopt;
}

// Collects words; a brace list multiplies the word being built.
class WordList {
 public:
  void add(char c) {
    for (std::string& word : current_) word.push_back(c);
    started_ = true;
  }
  // '' is a word even though it is empty.
  void start() { started_ = true; }
  void expand(const std::vector<std::string>& items) {
    std::vector<std::string> longer;
    for (const std::string& word : current_)
      for (const std::string& item : items) longer.push_back(word + item);
    current_ = std::move(longer);
    started_ = true;
  }
  void finish() {
    if (started_) words_.insert(words_.end(), current_.begin(), current_.end());
    current_.assign(1, "");
    started_ = false;
  }
  std::vector<std::string> take() {
    finish();
    return std::move(words_);
  }

 private:
  std::vector<std::string> words_, current_{""};
  bool started_ = false;
};

// Words as bash makes them, with plain brace lists expanded: src/{a,b}.cpp is src/a.cpp and src/b.cpp.
std::vector<std::string> split_words(const std::string& s) {
  WordList words;
  Quotes quotes;
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i], before = quotes.open();
    if (quotes.take(c)) {
      if (!before) words.start();
      else if (quotes.open()) words.add(c);
      continue;
    }
    if (is_blank(c)) {
      words.finish();
    } else if (const auto list = c == '{' ? brace_list(s, i) : std::nullopt) {
      words.expand(list->items);
      i = list->close;
    } else {
      words.add(c);
    }
  }
  return words.take();
}

std::string program_of(const std::vector<std::string>& words) { return fs::path(words[0]).filename().string(); }

// One command: no pipes, chaining, redirection, substitution, backgrounding, escapes or newlines.
bool is_simple(const std::string& cmd) {
  Quotes quotes;
  for (size_t i = 0; i < cmd.size(); ++i) {
    const char c = cmd[i];
    if (c == '\n' || c == '\r' || c == '\0') return false;
    if (quotes.open() != '\'') {
      if (c == '\\' || c == '`') return false;
      if (c == '$' && i + 1 < cmd.size() && (cmd[i + 1] == '(' || cmd[i + 1] == '{')) return false;
    }
    if (!quotes.take(c) && std::strchr(";&|<>", c)) return false;
  }
  return !quotes.open();
}

// Splits a command at unquoted | || && ; and newlines, without comments and harmless redirections.
// Fails on anything else that isn't a plain command: substitution, backgrounding, other redirections,
// escapes, or quotes that span lines. Every part has to be checked by itself.
class CommandSplitter {
 public:
  // With allow_writes, redirections to plain file names are allowed too, for the caller to check.
  CommandSplitter(const std::string& cmd, bool allow_writes) : cmd_(cmd), allow_writes_(allow_writes) {}

  std::vector<std::string> segments;
  std::vector<std::vector<std::string>> writes;  // with allow_writes: the files each segment writes

  bool split() {
    if (cmd_.find('\0') != std::string::npos || cmd_.find('\r') != std::string::npos) return false;
    for (; pos_ < cmd_.size(); ++pos_)
      if (!(quotes_.open() ? quoted() : unquoted())) return false;
    if (quotes_.open()) return false;
    end_segment();
    return !segments.empty() && !lone_write_;
  }

 private:
  char at(size_t i) const { return i < cmd_.size() ? cmd_[i] : '\0'; }
  bool substitution() const { return at(pos_) == '$' && (at(pos_ + 1) == '(' || at(pos_ + 1) == '{'); }

  bool keep() {
    quotes_.take(cmd_[pos_]);
    current_.push_back(cmd_[pos_]);
    return true;
  }

  bool quoted() {
    const char c = cmd_[pos_], next = at(pos_ + 1);
    if (c == '\n') return false;
    if (quotes_.open() == '"') {
      if (c == '`' || substitution()) return false;
      // Before any other character, a backslash in double quotes is just a backslash: "a\|b".
      if (c == '\\' && (next == '\0' || std::strchr("$`\"\\\n", next))) return false;
    }
    return keep();
  }

  bool unquoted() {
    const char c = cmd_[pos_], next = at(pos_ + 1);
    if (c == '\\' || c == '`' || c == '<' || substitution()) return false;
    if (c == '#' && (current_.empty() || is_blank(current_.back()))) {
      while (pos_ + 1 < cmd_.size() && cmd_[pos_ + 1] != '\n') ++pos_;
      return true;
    }
    if (c == '>' || (c == '&' && next == '>')) return redirection();
    if (c == ';' || c == '\n') return end_segment();
    if (c == '|' || (c == '&' && next == '&')) {
      if (next == c) ++pos_;
      return end_segment();
    }
    return c != '&' && keep();
  }

  bool end_segment() {
    if (!blank(current_, " \t")) {
      segments.push_back(current_);
      if (allow_writes_) writes.push_back(std::move(pending_));
    } else if (!pending_.empty()) {
      lone_write_ = true;  // a redirection without a command, which empties its file
    }
    pending_.clear();
    current_.clear();
    return true;
  }

  // Removes a descriptor number written before '>'. Digits are the descriptor only if they are the whole word.
  bool drop_descriptor() {
    const size_t blank_at = current_.find_last_of(" \t");
    const size_t start = blank_at == std::string::npos ? 0 : blank_at + 1;
    const std::string word = current_.substr(start);
    if (word == "1" || word == "2") {
      current_.resize(start);
      return true;
    }
    return word.empty() || word.find_first_not_of("0123456789") != std::string::npos;
  }

  // Reads a redirection's target from i, leaving i after it. /dev/null can't write a file; with
  // allow_writes, neither does anything else until the caller has checked it.
  bool target(size_t& i) {
    if (at(i) == '>') ++i;
    while (is_blank(at(i))) ++i;
    static const std::string_view null = "/dev/null";
    if (std::string_view(cmd_).substr(std::min(i, cmd_.size())).starts_with(null)) {
      i += null.size();
      return true;
    }
    if (!allow_writes_) return false;
    // Only plain names: anything bash could expand, and quotes, ask.
    const size_t start = i;
    while (alnum_or(at(i), "._/+@%:,=-")) ++i;
    if (i == start) return false;
    pending_.push_back(cmd_.substr(start, i - start));
    return true;
  }

  // The redirection at pos_, which is '>' (or the '&' of "&>"). Leaves a space in its place.
  bool redirection() {
    const bool both = cmd_[pos_] == '&';
    if (!both && !drop_descriptor()) return false;
    size_t end = pos_ + (both ? 2 : 1);
    if (!both && at(end) == '&' && (at(end + 1) == '1' || at(end + 1) == '2')) end += 2;  // between stdout and stderr
    else if (!target(end)) return false;
    if (end < cmd_.size() && !std::strchr(" \t\n;|&", cmd_[end])) return false;  // /dev/null/../x, 2>&1x
    current_.push_back(' ');
    pos_ = end - 1;
    return true;
  }

  const std::string& cmd_;
  const bool allow_writes_;
  size_t pos_ = 0;
  Quotes quotes_;
  std::string current_;
  std::vector<std::string> pending_;  // files the current segment writes
  bool lone_write_ = false;
};

// True when bash could turn part of a command from CommandSplitter into words this
// parser never sees. `globs` is set if there is any unquoted glob.
bool has_hidden_words(const std::string& cmd, bool& globs) {
  globs = false;
  Quotes quotes;
  char word_start = 0;  // first raw character of the current word
  for (size_t i = 0; i < cmd.size(); ++i) {
    const char c = cmd[i], quote = quotes.open();
    if (quote) {
      // "foo$" is literal, but "$VAR" could become an option and "$[..]" is evaluated.
      if (quote == '"' && c == '$' && (i + 1 >= cmd.size() || !std::strchr("\" |)/", cmd[i + 1]))) return true;
      quotes.take(c);
      continue;
    }
    if (is_blank(c)) {
      word_start = 0;
      continue;
    }
    // In some locales bash splits words on other blank bytes, such as 0xA0.
    if (static_cast<unsigned char>(c) >= 0x80 || static_cast<unsigned char>(c) < 0x20) return true;
    if (!word_start) word_start = c;
    if (const auto list = c == '{' ? brace_list(cmd, i) : std::nullopt) {  // split_words() expands these
      i = list->close;
      continue;
    }
    if (std::strchr("${()", c)) return true;  // $VAR, $'..', other braces, functions and subshells
    if (quotes.take(c)) continue;
    if (c == '*' || c == '?' || c == '[') {
      globs = true;
      // The workspace chooses its file names: `*` can expand to --pre=x, but src/*.cpp can't.
      if (!alnum_or(word_start, "._/~")) return true;
    }
  }
  return false;
}

// ---- what a word could name ----

// The word, and the values it may carry: attached to a short option, or after '='.
std::vector<std::string> path_readings(const std::string& word) {
  std::vector<std::string> out{word};
  if (word.size() > 2 && word[0] == '-' && word[1] != '-') out.push_back(word.substr(2));
  if (const size_t eq = word.find('='); eq != std::string::npos) out.push_back(word.substr(eq + 1));
  return out;
}

// Whether `path`, taken from `dir`, stays in `root` once the links that exist are followed.
bool resolves_inside(const std::string& path, const std::string& dir, const fs::path& root) {
  std::error_code ec;
  const fs::path full = fs::weakly_canonical(path[0] == '/' ? fs::path(path) : fs::path(dir) / path, ec);
  return !ec && path_inside(full, root);
}

// Whether a read-only command could show secrets: it prints environment variables
// or names a path that needs approval. Any word could be
// a path, including an option's attached value or the file in git's REV:FILE.
class SecretCheck {
 public:
  SecretCheck(const std::string& cwd, const std::string& log_dir, bool globs, bool outside)
      : cwd_(cwd), log_dir_(log_dir), globs_(globs), outside_(outside) {}

  bool shows(const std::vector<std::string>& words) {
    if (words.empty()) return false;
    static const std::set<std::string> no_files = {"echo", "printf", "basename", "dirname", "date", "which",
                                                   "type", "pwd", "true", "uname", "whoami", "hostname", "tr"};
    const std::string program = program_of(words);
    if (no_files.count(program)) return false;
    git_ = program == "git";  // it can also show files that exist only in its history
    for (size_t i = 1; i < words.size(); ++i) {
      const std::string& word = words[i];
      if (prints_environment(program, word)) return true;
      for (const std::string& reading : path_readings(word))
        if (sensitive(reading)) return true;
      if (size_t colon = word.rfind(':'); git_ && colon != std::string::npos && sensitive(word.substr(colon + 1)))
        return true;
    }
    return false;
  }

 private:
  // Both can print environment variables, API keys included; jq filters can also load files.
  static bool prints_environment(const std::string& program, const std::string& word) {
    const auto has = [&](std::string_view part) { return word.find(part) != std::string::npos; };
    if (program == "jq") return has("env") || has("ENV") || has("import") || has("include");
    return program == "ps" && (has("E") || (word[0] != '-' && has("e")));
  }

  bool sensitive(const std::string& word) const {
    if (word.empty()) return false;
    if (word[0] == '~') {
      const std::string home = env_value("HOME");
      if ((word.size() > 1 && word[1] != '/') || home.empty() || home[0] != '/') return true;  // ~user, ~+ or ~-
      if (path_needs_approval(home + word.substr(1), home.size())) return true;
      // If it was quoted, it's a file here that is really called "~".
    }
    return path_needs_approval(word, 0);
  }

  // `literal`: leading bytes of the word that can't be a pattern.
  bool path_needs_approval(const std::string& word, size_t literal) const {
    const std::string rest = word.substr(literal);
    if (globs_ && rest.find('[') != std::string::npos) return true;  // bash and glob(3) differ on these
    if (globs_ && rest.find_first_of("*?") != std::string::npos && match_needs_approval(word, literal)) return true;
    return sensitive_path(word, cwd_, !git_, log_dir_, true, outside_);
  }

  bool match_needs_approval(const std::string& word, size_t literal) const {
    std::string pattern;
    for (char c : (word[0] != '/' ? cwd_ + "/" : "") + word.substr(0, literal)) {
      if (std::strchr("*?[]\\", c)) pattern.push_back('\\');
      pattern.push_back(c);
    }
    pattern += word.substr(literal);
    glob_t matches{};
    const int rc = ::glob(pattern.c_str(), 0, nullptr, &matches);
    bool found = rc != 0 && rc != GLOB_NOMATCH;  // couldn't tell: ask
    for (size_t i = 0; rc == 0 && !found && i < static_cast<size_t>(matches.gl_pathc); ++i)
      found = sensitive_path(matches.gl_pathv[i], cwd_, true, log_dir_, true, outside_);
    globfree(&matches);
    return found;
  }

  const std::string& cwd_;
  const std::string& log_dir_;
  const bool globs_, outside_;
  bool git_ = false;
};

// ---- git's own configuration ----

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
  static const std::set<std::string> remote = {"url", "pushurl", "fetch", "tagopt", "prune", "gh-resolved"};
  if (exact.count(key)) return true;
  // section.subsection.name
  const size_t first = key.find('.'), last = key.rfind('.');
  if (first == std::string::npos || first == last) return false;
  const std::string section = key.substr(0, first);
  return section == "branch" || (section == "remote" && remote.count(key.substr(last + 1)) > 0);
}

// The fields of NUL-terminated output. Nothing if the last one isn't terminated.
std::optional<std::vector<std::string>> nul_fields(const std::string& output) {
  if (!output.empty() && output.back() != '\0') return std::nullopt;
  std::vector<std::string> fields;
  for (size_t pos = 0; pos < output.size();) {
    const size_t end = output.find('\0', pos);
    fields.push_back(output.substr(pos, end - pos));
    pos = end + 1;
  }
  return fields;
}

bool has_no_submodules(const std::string& cwd, const EnvList& env) {
  ProcResult r = run_process({"git", "ls-files", "--format=%(objectmode)", "--", ":/"}, cwd, 5000, nullptr, env);
  if (r.spawn_error.empty() && r.code == 0) return !r.dropped && r.output.find("160000") == std::string::npos;
  // git before 2.38 (Ubuntu 22.04 ships 2.34) has no --format: look for the mode that starts each --stage entry.
  r = run_process({"git", "ls-files", "--stage", "-z", "--", ":/"}, cwd, 5000, nullptr, env);
  const std::string later = std::string(1, '\0') + "160000 ";
  return r.spawn_error.empty() && r.code == 0 && !r.dropped && !r.output.starts_with("160000 ") &&
         r.output.find(later) == std::string::npos;
}

bool git_repo_is_harmless(const std::string& cwd) {
  const EnvList env = git_safe_env();
  // Listing config and the index runs nothing.
  const ProcResult r =
      run_process({"git", "config", "--list", "--show-scope", "--name-only", "-z"}, cwd, 5000, nullptr, env);
  if (!r.spawn_error.empty() || r.code != 0 || r.dropped) return false;
  const auto fields = nul_fields(r.output);  // scope, key, scope, key, ...
  if (!fields || fields->size() % 2) return false;
  bool in_repo = false;
  for (size_t i = 0; i < fields->size(); i += 2) {
    const std::string& scope = (*fields)[i];
    if (scope == "system" || scope == "global" || scope == "command") continue;  // the user's own config
    in_repo = true;
    if (!harmless_git_key((*fields)[i + 1])) return false;
  }
  // Submodules have their own config, which status and diff would use.
  return !in_repo || has_no_submodules(cwd, env);
}

bool is_assignment(const std::string& word) {
  const size_t eq = word.find('=');
  return eq != std::string::npos && word[0] != '-' && word.find('/') > eq;
}

bool uses_git(const std::vector<std::string>& segments) {
  return std::any_of(segments.begin(), segments.end(), [](const std::string& segment) {
    std::vector<std::string> words = split_words(segment);
    // The program comes after `export` and any NAME=value words.
    words.erase(words.begin(), std::find_if(words.begin(), words.end(), [](const std::string& word) {
                  return word != "export" && !is_assignment(word);
                }));
    return !words.empty() && program_of(words) == "git";
  });
}

// Whether one part of a command only reads. A glob can become several arguments, or a sed script;
// git keeps asking for any glob.
bool read_only_part(const std::vector<std::string>& words, bool globs) {
  const std::string program = program_of(words);
  if (globs && (program == "uniq" || program == "git" || program == "sed" || program == "cd")) return false;
  return read_only_segment(words);
}

// ---- running without asking ----

// Not variables that make programs load or run something else.
bool harmless_variable(const std::string& name) {
  if (name.empty() || !(std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_')) return false;
  if (!std::all_of(name.begin(), name.end(), [](char c) { return alnum_or(c, "_"); })) return false;
  static const std::set<std::string> exact = {"PATH", "ENV", "IFS", "CDPATH", "HOME", "PROMPT_COMMAND", "PS4", "SHELLOPTS",
                                              "TMPDIR", "NODE_OPTIONS", "NODE_PATH", "RUSTC", "MAKEFLAGS", "MAKEFILES"};
  if (exact.count(name)) return false;
  for (const char* prefix : {"LD_", "DYLD_", "GIT_", "BASH_", "NPM_CONFIG_", "npm_config_", "CARGO_", "PYTHON", "PERL",
                             "RUBY", "ZDOTDIR", "BUNDLE_", "GEM_"})
    if (name.starts_with(prefix)) return false;
  for (const char* suffix : {"EDITOR", "PAGER", "SHELL", "RUNNER", "WRAPPER", "_COMMAND", "_CMD", "_HOOK"})
    if (name.ends_with(suffix)) return false;
  return true;
}

// Whether a command's parts are joined only by && (no |, ||, ;, & or newlines outside quotes).
bool only_and_chain(const std::string& cmd) {
  Quotes quotes;
  for (size_t i = 0; i < cmd.size(); ++i) {
    const char c = cmd[i];
    if (quotes.take(c)) continue;
    if (c == '&') {
      const char next = i + 1 < cmd.size() ? cmd[i + 1] : '\0';
      if (next == '&' || next == '>') {  // &&, or &> which is a redirection
        ++i;
        continue;
      }
      if (i > 0 && cmd[i - 1] == '>') continue;  // 2>&1
    }
    if (std::strchr("|;&\n", c)) return false;
  }
  return true;
}

// Goes through a command's parts in order, following where `cd` leaves the shell.
class AutoRun {
 public:
  AutoRun(const std::string& root, const std::string& log_dir, const AutoPolicy& policy, bool chained)
      : root_(root), log_dir_(log_dir), policy_(policy), changes_(policy.dev && policy.edits), chained_(chained),
        dirs_{root} {}

  // Whether this part may run unprompted. `writes` are the files its redirections write.
  bool allows(const std::string& segment, const std::vector<std::string>& writes) {
    bool globs = false;
    if (has_hidden_words(segment, globs)) return false;
    std::vector<std::string> words = split_words(segment);
    const std::vector<std::string> typed = words;  // with any `export` and NAME=value words
    if (words.empty() || !take_assignments(words)) return false;
    for (const std::string& target : writes)
      if (!may_write(target)) return false;
    if (words.empty()) return true;  // only variables, but a redirection still wrote its file
    if (read_only_part(words, globs))
      return words[0] == "cd" ? change_dir(words) : !shows_secrets(typed, words, globs, policy_.outside);
    // Changes, which undo can put back, stay in cwd, whatever reads may do.
    if (!changes_) return false;
    if (workspace_change(words, dirs_, root_)) return true;
    if (!dev_command(words)) return false;
    return stays_inside(words) && !shows_secrets(typed, words, globs, false);
  }

 private:
  // Drops leading NAME=value words: variables for this command, or with export for the rest.
  bool take_assignments(std::vector<std::string>& words) const {
    const bool exported = words[0] == "export";
    size_t first = exported ? 1 : 0;
    for (; first < words.size() && is_assignment(words[first]); ++first)
      if (!changes_ || !safe_assignment(words[first])) return false;
    if (exported && first != words.size()) return false;
    words.erase(words.begin(), words.begin() + static_cast<long>(first));
    return true;
  }

  // Only plain values: a path in one must stay in the folder.
  bool safe_assignment(const std::string& word) const {
    const size_t eq = word.find('=');
    if (!harmless_variable(word.substr(0, eq))) return false;
    const std::string value = word.substr(eq + 1);
    if (value.find_first_of(" \t") != std::string::npos) return false;
    return value.find('/') == std::string::npos || inside_from_every_dir(value);
  }

  bool inside_from_every_dir(const std::string& path) const {
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(root_, ec);
    return std::all_of(dirs_.begin(), dirs_.end(),
                       [&](const std::string& dir) { return resolves_inside(path, dir, root); });
  }

  // Whether every word of a development command that could be a path stays in the folder. Unlike reads,
  // paths that don't exist yet count too: they are what the command makes.
  bool stays_inside(const std::vector<std::string>& words) const {
    for (const std::string& word : words)
      for (const std::string& reading : path_readings(word))
        if (!reading.empty() && (reading[0] == '~' || !inside_from_every_dir(reading))) return false;
    return true;
  }

  // `words` is the command itself, which says what its arguments mean. With variables in front, everything typed
  // is checked as well, so neither their values nor a program that opens no files hides the name of a secret.
  bool shows_secrets(const std::vector<std::string>& typed, const std::vector<std::string>& words, bool globs,
                     bool outside) const {
    return std::any_of(dirs_.begin(), dirs_.end(), [&](const std::string& dir) {
      SecretCheck check(dir, log_dir_, globs, outside);
      return check.shows(words) || (typed.size() != words.size() && check.shows(typed));
    });
  }

  // An ordinary file in the folder, or a temporary one.
  bool may_write(const std::string& target) const {
    // A temporary file only when named as one, not reached with ../ from a folder that happens to be in /tmp.
    if (target[0] == '/' && temp_path(target)) return true;
    return std::all_of(dirs_.begin(), dirs_.end(), [&](const std::string& dir) {
      return ordinary_write(target[0] == '/' ? target : dir + "/" + target, root_);
    });
  }

  // Moves to where `cd` goes from each folder, if every one is in the root. A relative name may depend on
  // CDPATH, so it only counts without one, or when it starts with ./ or ../.
  // When every part is joined by &&, what follows a cd only runs once it has happened.
  bool change_dir(const std::vector<std::string>& words) {
    if (words.size() != 2 || words[1].empty() || words[1][0] == '-' || words[1][0] == '~') return false;
    const std::string& to = words[1];
    const bool explicit_path = to[0] == '/' || to.starts_with("./") || to.starts_with("../") || to == "..";
    if (!explicit_path && !env_value("CDPATH").empty()) return false;
    std::error_code ec;
    const fs::path root = fs::canonical(root_, ec);
    if (ec) return false;
    // Otherwise where it was counts too, in case the cd didn't happen (`cd x || true`, `cd x; y`, a pipe).
    std::vector<std::string> next = chained_ ? std::vector<std::string>{} : dirs_;
    for (const std::string& dir : dirs_) {
      const fs::path there = fs::canonical(to[0] == '/' ? fs::path(to) : fs::path(dir) / to, ec);
      if (ec || !path_inside(there, root)) return false;
      if (std::find(next.begin(), next.end(), there.string()) == next.end()) next.push_back(there.string());
    }
    if (next.size() > 8) return false;
    dirs_ = std::move(next);
    return true;
  }

  const std::string& root_;
  const std::string& log_dir_;
  const AutoPolicy& policy_;
  const bool changes_;  // development work and file changes in cwd, which undo covers
  const bool chained_;
  std::vector<std::string> dirs_;  // where each part may run, after the cds before it
};

}  // namespace

bool is_read_only_command(const std::string& cmd) {
  CommandSplitter splitter(cmd, false);
  if (!splitter.split()) return false;
  return std::all_of(splitter.segments.begin(), splitter.segments.end(), [](const std::string& segment) {
    bool globs = false;
    if (has_hidden_words(segment, globs)) return false;
    const std::vector<std::string> words = split_words(segment);
    return !words.empty() && read_only_part(words, globs);
  });
}

bool can_auto_run(const std::string& cmd, const std::string& cwd, const std::string& log_dir, const AutoPolicy& policy) {
  CommandSplitter splitter(cmd, policy.dev && policy.edits);
  if (!splitter.split()) return false;
  std::error_code ec;
  const std::string root = fs::canonical(cwd.empty() ? fs::current_path() : fs::path(cwd), ec).string();
  if (ec) return false;
  AutoRun run(root, log_dir, policy, only_and_chain(cmd));
  static const std::vector<std::string> no_writes;
  for (size_t i = 0; i < splitter.segments.size(); ++i)
    if (!run.allows(splitter.segments[i], splitter.writes.empty() ? no_writes : splitter.writes[i])) return false;
  return !uses_git(splitter.segments) || git_repo_is_harmless(cwd);
}

EnvList git_safe_env() {
  // Keep any settings the user passes this way, and add two after them.
  const char* count = std::getenv("GIT_CONFIG_COUNT");
  int n = count ? std::max(std::atoi(count), 0) : 0;
  EnvList env = {{"GIT_OPTIONAL_LOCKS", "0"},
                 {"GIT_NO_LAZY_FETCH", "1"},
                 {"GIT_ALLOW_PROTOCOL", "none"},
                 {"GIT_CONFIG_COUNT", std::to_string(n + 2)}};
  for (const auto& [key, value] : {std::pair{"core.fsmonitor", "false"}, std::pair{"core.hooksPath", "/dev/null"}}) {
    env.push_back({"GIT_CONFIG_KEY_" + std::to_string(n), key});
    env.push_back({"GIT_CONFIG_VALUE_" + std::to_string(n), value});
    ++n;
  }
  return env;
}

std::string bash_always_key(const std::string& cmd) {
  if (blank(cmd) || !dangerous_reason(cmd).empty()) return "";  // dangerous commands ask every time
  // Other programs' arguments can run code (`bash -c`, `npm test --script-shell`,
  // `go test -exec`) or do far more (`rm -rf`), so only the exact command is remembered.
  bool globs = false;
  const std::vector<std::string> w = split_words(cmd);
  if (is_simple(cmd) && w.size() > 1 && w[0] == "git" && (w[1] == "add" || w[1] == "commit") && !has_hidden_words(cmd, globs))
    return "bash:git " + w[1];
  return "bash=" + cmd;
}

}  // namespace ax
