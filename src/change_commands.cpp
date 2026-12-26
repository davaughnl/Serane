// Commands that only change files in the workspace, which undo can put back.
#include "change_commands.hpp"

#include <glob.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <set>
#include <string_view>

#include "path_policy.hpp"
#include "util.hpp"

namespace fs = std::filesystem;

namespace ax {

namespace {

using Words = std::vector<std::string>;

// Options a program may have here: letters after a single dash (every letter must be listed), and whole words.
struct Options {
  const char* letters;
  std::set<std::string> words;

  bool allow(const std::string& word) const {
    if (words.count(word)) return true;
    return word[1] != '-' &&
           std::all_of(word.begin() + 1, word.end(), [this](char c) { return std::strchr(letters, c) != nullptr; });
  }
};

// Splits words after the program into operands, checking every option. Everything after "--" is an operand.
bool operands_of(const Words& w, const Options& allowed, Words& out) {
  bool options = true;
  for (size_t i = 1; i < w.size(); ++i) {
    const std::string& word = w[i];
    if (options && word == "--") options = false;
    else if (!options || word.size() < 2 || word[0] != '-') out.push_back(word);
    else if (!allowed.allow(word)) return false;
  }
  return true;
}

bool has_glob(const std::string& word) { return word.find_first_of("*?[") != std::string::npos; }

// Every path a word can stand for from each folder: itself, or what a glob matches (bash leaves an unmatched glob
// as it is). False when that can't be known.
bool expand(const std::string& word, const std::vector<std::string>& dirs, std::vector<std::string>& out) {
  for (const std::string& dir : dirs) {
    const std::string full = !word.empty() && word[0] == '/' ? word : dir + "/" + word;
    if (!has_glob(word)) {
      out.push_back(full);
      continue;
    }
    if (word.find('[') != std::string::npos || word[0] == '~') return false;  // bash and glob(3) differ on these
    std::string pattern;
    for (char c : full.substr(0, full.size() - word.size())) {
      if (std::strchr("*?[]\\", c)) pattern.push_back('\\');
      pattern.push_back(c);
    }
    pattern += word;
    glob_t g{};
    const int rc = ::glob(pattern.c_str(), 0, nullptr, &g);
    if (rc != 0 && rc != GLOB_NOMATCH) return globfree(&g), false;
    if (rc == GLOB_NOMATCH) out.push_back(full);
    for (size_t i = 0; rc == 0 && i < static_cast<size_t>(g.gl_pathc); ++i) out.push_back(g.gl_pathv[i]);
    globfree(&g);
  }
  return true;
}

// Whether there are words, every path each stands for is known, and `allowed` holds for all of them.
template <class Allowed>
bool every_path(const std::vector<std::string>& words, const std::vector<std::string>& dirs, bool globs, Allowed allowed) {
  if (words.empty()) return false;
  for (const std::string& word : words) {
    std::vector<std::string> paths;
    if (word.empty() || word[0] == '~' || (!globs && has_glob(word)) || !expand(word, dirs, paths)) return false;
    for (const std::string& p : paths)
      if (!allowed(word, p)) return false;
  }
  return true;
}

// Entries the command removes, renames or replaces.
bool all_removable(const std::vector<std::string>& words, const std::vector<std::string>& dirs, const std::string& root) {
  return every_path(words, dirs, true, [&](const std::string&, const std::string& p) { return removable_path(p, root); });
}

// Files written in place: another name for one (a hard link) changes too.
bool all_writable(const std::vector<std::string>& words, const std::vector<std::string>& dirs, const std::string& root,
                  bool temp) {
  return every_path(words, dirs, false, [&](const std::string& word, const std::string& p) {
    return ordinary_write(p, root) || (temp && word[0] == '/' && temp_path(p));
  });
}

// Words that may name a path, such as git's, must stay in root from every folder.
bool in_root(const std::string& word, const std::vector<std::string>& dirs, const std::string& root) {
  if (word.empty()) return true;
  if (word[0] == '~') return false;
  std::error_code ec;
  const fs::path r = fs::weakly_canonical(root, ec);
  if (ec) return false;
  for (const std::string& dir : dirs) {
    const fs::path full = fs::weakly_canonical(word[0] == '/' ? fs::path(word) : fs::path(dir) / word, ec);
    if (ec || !path_inside(full, r)) return false;
  }
  return true;
}

// ---------------------------------------------------------------- commands on files

// Whether using `path` as it stands stays in root: a link there is followed to where it leads.
bool leads_inside(const std::string& path, const std::string& root) {
  std::error_code ec;
  if (!fs::is_symlink(path, ec)) return true;
  const fs::path real = fs::canonical(path, ec);
  return !ec && removable_path(real.string(), root);
}

// Whether cp may write at `path`: a file, or a link to one, is written in place.
bool lands_inside(const std::string& path, const std::string& root) {
  struct stat st {};
  if (lstat(path.c_str(), &st) != 0) return errno == ENOENT;
  if (stat(path.c_str(), &st) == 0 && !S_ISDIR(st.st_mode)) return ordinary_write(path, root);
  return leads_inside(path, root);
}

// The same for everything a recursive copy may write over under `dir`. A tree too big to check asks.
bool tree_inside(const std::string& dir, const std::string& root) {
  std::error_code ec;
  if (!fs::is_directory(dir, ec)) return true;
  int left = 20000;
  for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    const bool linked = it->is_symlink(ec) || (!ec && it->is_regular_file(ec) && !ec && it->hard_link_count(ec) > 1);
    if (ec || --left < 0 || (linked && !lands_inside(it->path().string(), root))) return false;
  }
  return !ec;
}

bool removes(const Words& operands, const Words& dirs, const std::string& root) {
  return all_removable(operands, dirs, root);
}

bool moves(const Words& operands, const Words& dirs, const std::string& root) {
  if (operands.size() < 2 || !all_removable(operands, dirs, root)) return false;
  // Into a linked folder is into wherever it leads.
  return every_path({operands.back()}, dirs, true, [&](const std::string&, const std::string& p) {
    std::error_code ec;
    return !fs::is_directory(p, ec) || leads_inside(p, root);
  });
}

bool copies(const Words& operands, const Words& dirs, const std::string& root) {
  if (operands.size() < 2) return false;
  const std::string& target = operands.back();
  Words targets;
  if (has_glob(target) || !expand(target, dirs, targets)) return false;
  const Words sources(operands.begin(), operands.end() - 1);
  // A file that is there is written in place, keeping its identity; anything else is a new entry. Into a folder,
  // the same holds for each entry the copy lands on.
  const bool safe = std::all_of(targets.begin(), targets.end(), [&](const std::string& path) {
    struct stat st {};
    const bool there = stat(path.c_str(), &st) == 0;
    if (there && !S_ISDIR(st.st_mode)) return ordinary_write(path, root);
    if (!removable_path(path, root)) return false;
    if (!there) return true;
    return leads_inside(path, root) && every_path(sources, dirs, true, [&](const std::string&, const std::string& from) {
             const std::string to = (fs::path(path) / fs::path(from).filename()).string();
             std::error_code ec;
             return lands_inside(to, root) && (!fs::is_directory(from, ec) || tree_inside(to, root));
           });
  });
  return safe && all_removable(sources, dirs, root);
}

// Three octal digits, or comma-separated [ugoa]*[-+=][rwxX]*: no setuid, setgid or sticky bits.
// Read by hand: std::regex recurses for each character, and a long mode overflows the stack.
bool chmod_mode(const std::string& mode) {
  if (mode.size() == 3 && mode.find_first_not_of("01234567") == std::string::npos) return true;
  size_t at = 0;
  const auto skip = [&](const char* chars) { at = std::min(mode.find_first_not_of(chars, at), mode.size()); };
  for (;;) {
    skip("ugoa");
    if (at == mode.size() || (mode[at] != '-' && mode[at] != '+' && mode[at] != '=')) return false;
    ++at;
    skip("rwxX");
    if (at == mode.size()) return true;
    if (mode[at++] != ',') return false;
  }
}

bool changes_mode(const Words& operands, const Words& dirs, const std::string& root) {
  // chmod follows a link it is given, so what it leads to counts as well.
  return operands.size() >= 2 && chmod_mode(operands[0]) &&
         every_path(Words(operands.begin() + 1, operands.end()), dirs, true, [&](const std::string&, const std::string& p) {
           return removable_path(p, root) && leads_inside(p, root);
         });
}

bool appends(const Words& operands, const Words& dirs, const std::string& root) {
  return all_writable(operands, dirs, root, true);
}

struct FileCommand {
  std::string_view name;
  Options options;
  bool (*allows)(const Words& operands, const Words& dirs, const std::string& root);
};

const std::vector<FileCommand>& file_commands() {
  static const std::vector<FileCommand> commands = {
      {"rm", {"rRfdv", {"--recursive", "--force", "--dir", "--verbose"}}, removes},
      {"rmdir", {"pv", {"--parents", "--verbose"}}, removes},
      {"mv", {"fvn", {"--force", "--verbose", "--no-clobber"}}, moves},
      // Not -L or -H: they copy what links lead to, which may be outside.
      {"cp", {"rRpafvnP", {"--recursive", "--force", "--verbose", "--no-clobber", "--preserve", "--archive"}}, copies},
      {"chmod", {"Rvf", {"--recursive", "--verbose"}}, changes_mode},
      {"tee", {"ai", {"--append"}}, appends},
  };
  return commands;
}

// ---------------------------------------------------------------- sed -i

struct SedCall {
  bool in_place = false;
  Words scripts, files;
};

bool plain_suffix(std::string_view suffix) {
  return std::all_of(suffix.begin(), suffix.end(),
                     [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || std::strchr("._~-", c); });
}

// False for an option that isn't known to be harmless.
bool parse_sed(const Words& w, SedCall& call) {
  static const std::set<std::string> harmless = {"-E", "-r", "-n", "-s", "--regexp-extended"};
  size_t i = 1;
  for (; i < w.size(); ++i) {
    const std::string& s = w[i];
    if (s == "--") {
      ++i;
      break;
    }
    if (s.empty() || s[0] != '-') break;
    if (s == "-i") {
      call.in_place = true;
#ifdef __APPLE__
      // BSD sed: the next word is the backup suffix, even when it's empty.
      if (++i >= w.size() || !plain_suffix(w[i])) return false;
#endif
    } else if (s.starts_with("-i") || s.starts_with("--in-place=")) {
      call.in_place = true;
      if (!plain_suffix(std::string_view(s).substr(s[1] == 'i' ? 2 : 11))) return false;  // a backup somewhere else
    } else if (s == "--in-place") {
      call.in_place = true;
    } else if (s == "-e" || s == "--expression") {
      if (++i >= w.size()) return false;
      call.scripts.push_back(w[i]);
    } else if (!harmless.count(s)) {
      return false;
    }
  }
  if (call.scripts.empty() && i < w.size()) call.scripts.push_back(w[i++]);
  call.files.assign(w.begin() + static_cast<long>(i), w.end());
  return true;
}

bool sed_in_place(const Words& w, const Words& dirs, const std::string& root) {
  SedCall call;
  if (!parse_sed(w, call) || !call.in_place || call.scripts.empty()) return false;
  if (!std::all_of(call.scripts.begin(), call.scripts.end(), sed_edit_script)) return false;
  // GNU sed takes options after the files too.
  if (std::any_of(call.files.begin(), call.files.end(), [](const std::string& f) { return f.starts_with('-'); }))
    return false;
  return all_writable(call.files, dirs, root, false);
}

// Reads a sed script piece by piece. Each step says whether what it read is allowed.
class SedReader {
 public:
  explicit SedReader(const std::string& text) : text_(text) {}

  bool done() {
    skip(" ;\n");
    return at_ == text_.size();
  }

  // An optional address or range, then s, d, p or =, up to the end of the command.
  bool command() {
    if (!address()) return false;
    if (next_is(',')) {
      ++at_;
      if (!address()) return false;
    }
    skip(" ");
    if (at_ == text_.size()) return false;
    const char verb = text_[at_++];
    if (verb == 's' ? !substitution() : !std::strchr("dp=", verb)) return false;
    skip(" ");
    return at_ == text_.size() || next_is(';') || next_is('\n');
  }

 private:
  bool next_is(char c) const { return at_ < text_.size() && text_[at_] == c; }
  bool next_is_digit() const { return at_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[at_])); }
  void skip(std::string_view chars) {
    while (at_ < text_.size() && chars.find(text_[at_]) != chars.npos) ++at_;
  }

  bool address() {
    if (next_is('$')) {
      ++at_;
    } else if (next_is('/')) {
      ++at_;
      return past('/', true);
    } else {
      while (next_is_digit()) ++at_;
    }
    return true;
  }

  bool substitution() {
    if (at_ >= text_.size()) return false;
    const char delim = text_[at_++];
    if (delim == '\\' || delim == '\n' || delim == ' ') return false;
    if (!past(delim, true) || !past(delim, false)) return false;
    while (at_ < text_.size() && std::strchr("gIipmM0123456789", text_[at_])) ++at_;  // not w (writes) or e (runs)
    return true;
  }

  // Past a regex or replacement ending in `delim`, with backslash escapes and, in a regex, bracket expressions.
  bool past(char delim, bool regex) {
    while (at_ < text_.size()) {
      const char c = text_[at_];
      if (c == '\n') return false;
      if (c == '\\') {
        at_ += 2;
      } else if (regex && c == '[') {
        if (!brackets()) return false;
      } else {
        ++at_;
        if (c == delim) return true;
      }
    }
    return false;
  }

  // Past [...] or [^...], in which a leading ] stands for itself.
  bool brackets() {
    size_t i = at_ + 1;
    if (i < text_.size() && text_[i] == '^') ++i;
    if (i < text_.size() && text_[i] == ']') ++i;
    const size_t close = text_.find(']', i);
    if (close == std::string::npos) return false;
    at_ = close + 1;
    return true;
  }

  const std::string& text_;
  size_t at_ = 0;
};

// ---------------------------------------------------------------- git

// Options that run a program, write outside the folder, reach the network or wait for an editor.
bool forbidden_git_option(const std::string& subcommand, const std::string& word) {
  static const std::set<std::string> never = {"--exec", "--upload-pack", "--receive-pack", "--git-dir", "--work-tree",
                                              "--output", "--config", "--strategy", "--interactive",
                                              "--recurse-submodules", "--edit", "--patch", "--template"};
  static const std::set<std::string> never_short = {"-c", "-e", "-p", "-x", "-X", "-i"};
  static const std::set<std::string> merges = {"merge", "rebase", "cherry-pick", "revert"};
  if (never_short.count(word)) return true;
  // git takes a long option cut short, such as --exe for --exec.
  if (const std::string name = word.substr(0, word.find('=')); name.size() > 2 && name.starts_with("--")) {
    const auto full = never.lower_bound(name);
    if (full != never.end() && full->starts_with(name)) return true;
  }
  // and short ones joined, such as -qx.
  if (subcommand == "rebase" && word.starts_with('-') && !word.starts_with("--") &&
      word.find_first_of("xXisep") != std::string::npos)
    return true;
  if (merges.count(subcommand) && word.starts_with("-s")) return true;  // a merge strategy is a program
  // clean: ignored files (-x, -X) or interactive
  return subcommand == "clean" && word[0] == '-' && word[1] != '-' && word.find_first_of("xXi") != std::string::npos;
}

bool git_change(const Words& w, const Words& dirs, const std::string& root) {
  // Local commands whose changes undo can put back (it saves the files before them) or git itself can (the reflog).
  // Not push, pull, fetch, clone or submodule commands: they reach other machines.
  static const std::set<std::string> local = {"add", "commit", "checkout", "switch", "restore", "stash", "branch", "mv",
                                              "rm", "reset", "tag", "merge", "rebase", "cherry-pick", "revert", "clean"};
  if (w.size() < 2 || !local.count(w[1])) return false;  // nothing before the subcommand, such as -c or --git-dir
  bool message = false;  // the next word is a commit or tag message
  for (size_t i = 2; i < w.size(); ++i) {
    const std::string& word = w[i];
    if (message) {
      message = false;
    } else if (word == "-m" || word == "--message") {
      message = true;
    } else if (!word.starts_with("--message=")) {
      if (forbidden_git_option(w[1], word)) return false;
      const size_t eq = word.find('=');
      const bool option_value = eq != std::string::npos && word[0] == '-';
      if (!in_root(option_value ? word.substr(eq + 1) : word, dirs, root)) return false;
    }
  }
  return !message;
}

}  // namespace

bool sed_edit_script(const std::string& script) {
  SedReader reader(script);
  bool any = false;
  for (; !reader.done(); any = true)
    if (!reader.command()) return false;
  return any;
}

bool workspace_change(const std::vector<std::string>& w, const std::vector<std::string>& dirs, const std::string& root) {
  if (w.empty() || dirs.empty()) return false;
  const std::string& program = w[0];
  if (program == "sed") return sed_in_place(w, dirs, root);
  if (program == "git") return git_change(w, dirs, root);
  for (const FileCommand& command : file_commands()) {
    if (command.name != program) continue;
    Words operands;
    return operands_of(w, command.options, operands) && command.allows(operands, dirs, root);
  }
  return false;
}

}  // namespace ax
