// Commands that only change files in the workspace, which undo can put back.
#include "change_commands.hpp"

#include <glob.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <set>

#include "path_policy.hpp"
#include "util.hpp"

namespace fs = std::filesystem;

namespace ax {

namespace {

// Options a program may have here: letters after a single dash (every letter must be listed), and whole words.
struct Options {
  const char* letters;
  std::set<std::string> words;
};

// Splits words after the program into operands, checking every option. Everything after "--" is an operand.
bool operands_of(const std::vector<std::string>& w, size_t from, const Options& ok, std::vector<std::string>& out) {
  bool options = true;
  for (size_t i = from; i < w.size(); ++i) {
    const std::string& word = w[i];
    if (options && word == "--") {
      options = false;
      continue;
    }
    if (!options || word.size() < 2 || word[0] != '-') {
      out.push_back(word);
      continue;
    }
    if (ok.words.count(word)) continue;
    if (word[1] == '-') return false;
    for (size_t k = 1; k < word.size(); ++k)
      if (!std::strchr(ok.letters, word[k])) return false;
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

bool chmod_mode(const std::string& m) {
  if (m.size() == 3 && std::all_of(m.begin(), m.end(), [](char c) { return c >= '0' && c <= '7'; })) return true;
  size_t i = 0;
  for (;;) {  // [ugoa]*[-+=][rwxX]*, comma-separated: no setuid, setgid or sticky bits
    while (i < m.size() && std::strchr("ugoa", m[i])) ++i;
    if (i == m.size() || !std::strchr("-+=", m[i])) return false;
    ++i;
    while (i < m.size() && std::strchr("rwxX", m[i])) ++i;
    if (i == m.size()) return true;
    if (m[i++] != ',') return false;
  }
}

bool sed_in_place(const std::vector<std::string>& w, const std::vector<std::string>& dirs, const std::string& root) {
  bool in_place = false;
  std::vector<std::string> scripts;
  size_t i = 1;
  auto plain_suffix = [](const std::string& s) {
    return std::all_of(s.begin(), s.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || std::strchr("._~-", c); });
  };
  for (; i < w.size(); ++i) {
    const std::string& s = w[i];
    if (s == "--") {
      ++i;
      break;
    }
    if (s.empty() || s[0] != '-') break;
    if (s == "-i") {
      in_place = true;
#ifdef __APPLE__
      // BSD sed: the next word is the backup suffix, even when it's empty.
      if (++i >= w.size() || !plain_suffix(w[i])) return false;
#endif
    } else if (s.starts_with("-i") || s.starts_with("--in-place=")) {
      in_place = true;
      if (!plain_suffix(s.substr(s[1] == 'i' ? 2 : 11))) return false;  // a backup somewhere else
    } else if (s == "--in-place") {
      in_place = true;
    } else if (s == "-e" || s == "--expression") {
      if (++i >= w.size()) return false;
      scripts.push_back(w[i]);
    } else if (s != "-E" && s != "-r" && s != "-n" && s != "-s" && s != "--regexp-extended") {
      return false;
    }
  }
  if (!in_place) return false;
  if (scripts.empty()) {
    if (i >= w.size()) return false;
    scripts.push_back(w[i++]);
  }
  if (!std::all_of(scripts.begin(), scripts.end(), sed_edit_script)) return false;
  const std::vector<std::string> files(w.begin() + static_cast<long>(i), w.end());
  // GNU sed takes options after the files too.
  if (std::any_of(files.begin(), files.end(), [](const std::string& f) { return f.starts_with('-'); })) return false;
  return all_writable(files, dirs, root, false);
}

bool git_change(const std::vector<std::string>& w, const std::vector<std::string>& dirs, const std::string& root) {
  // Local commands whose changes undo can put back (it saves the files before them) or git itself can (the reflog).
  // Not push, pull, fetch, clone or submodule commands: they reach other machines.
  static const std::set<std::string> local = {"add", "commit", "checkout", "switch", "restore", "stash", "branch", "mv",
                                              "rm", "reset", "tag", "merge", "rebase", "cherry-pick", "revert", "clean"};
  if (w.size() < 2 || !local.count(w[1])) return false;  // nothing before the subcommand, such as -c or --git-dir
  const std::string& sub = w[1];
  bool message = false;  // the next word is a commit or tag message
  for (size_t i = 2; i < w.size(); ++i) {
    const std::string& word = w[i];
    if (message || word == "-m" || word == "--message") {
      message = !message;
      continue;
    }
    if (word.starts_with("--message=")) continue;
    const std::string name = word.substr(0, word.find('='));
    // Options that run a program, write outside the folder, reach the network or wait for an editor.
    static const std::set<std::string> never = {"--exec", "--upload-pack", "--receive-pack", "--git-dir", "--work-tree",
                                                "--output", "--config", "--strategy", "--interactive",
                                                "--recurse-submodules", "--edit", "--patch", "--template"};
    if (never.count(name) || word == "-c" || word == "-e" || word == "-p" || word == "-x" || word == "-X" ||
        word == "-i")
      return false;
    if ((sub == "merge" || sub == "rebase" || sub == "cherry-pick" || sub == "revert") && word.starts_with("-s"))
      return false;  // a merge strategy is a program
    if (sub == "clean" && word[0] == '-' && word[1] != '-' && word.find_first_of("xXi") != std::string::npos)
      return false;  // ignored files (-x, -X) or interactive
    if (!in_root(word[0] == '-' && word.find('=') != std::string::npos ? word.substr(word.find('=') + 1) : word, dirs, root))
      return false;
  }
  return !message;
}

}  // namespace

bool sed_edit_script(const std::string& script) {
  size_t i = 0;
  // Past a regex or replacement ending in `delim`, with backslash escapes and, in a regex, bracket expressions.
  auto skip_to = [&](char delim, bool regex) {
    while (i < script.size()) {
      const char c = script[i];
      if (c == '\n') return false;
      if (c == '\\') {
        i += 2;
        continue;
      }
      if (regex && c == '[') {
        size_t j = i + 1;
        if (j < script.size() && script[j] == '^') ++j;
        if (j < script.size() && script[j] == ']') ++j;
        j = script.find(']', j);
        if (j == std::string::npos) return false;
        i = j + 1;
        continue;
      }
      ++i;
      if (c == delim) return true;
    }
    return false;
  };
  auto address = [&] {
    if (i >= script.size()) return true;
    if (script[i] == '$') return ++i, true;
    if (std::isdigit(static_cast<unsigned char>(script[i]))) {
      while (i < script.size() && std::isdigit(static_cast<unsigned char>(script[i]))) ++i;
      return true;
    }
    if (script[i] == '/') return ++i, skip_to('/', true);
    return true;  // none
  };
  auto blanks = [&] { while (i < script.size() && script[i] == ' ') ++i; };
  bool any = false;
  for (;;) {
    while (i < script.size() && (script[i] == ' ' || script[i] == ';' || script[i] == '\n')) ++i;
    if (i == script.size()) return any;
    if (!address()) return false;
    if (i < script.size() && script[i] == ',') {
      ++i;
      if (!address()) return false;
    }
    blanks();
    if (i == script.size()) return false;
    const char cmd = script[i++];
    if (cmd == 's') {
      if (i >= script.size()) return false;
      const char delim = script[i++];
      if (delim == '\\' || delim == '\n' || delim == ' ') return false;
      if (!skip_to(delim, true) || !skip_to(delim, false)) return false;
      while (i < script.size() && std::strchr("gIipmM0123456789", script[i])) ++i;  // not w (writes) or e (runs)
    } else if (!std::strchr("dp=", cmd)) {
      return false;
    }
    blanks();
    if (i < script.size() && script[i] != ';' && script[i] != '\n') return false;
    any = true;
  }
}

bool workspace_change(const std::vector<std::string>& w, const std::vector<std::string>& dirs, const std::string& root) {
  if (w.empty() || dirs.empty()) return false;
  const std::string& prog = w[0];
  std::vector<std::string> ops;
  auto operands = [&](const Options& ok) { return operands_of(w, 1, ok, ops); };
  if (prog == "rm")
    return operands({"rRfdv", {"--recursive", "--force", "--dir", "--verbose"}}) && all_removable(ops, dirs, root);
  if (prog == "rmdir") return operands({"pv", {"--parents", "--verbose"}}) && all_removable(ops, dirs, root);
  if (prog == "mv")
    return operands({"fvn", {"--force", "--verbose", "--no-clobber"}}) && ops.size() >= 2 && all_removable(ops, dirs, root);
  if (prog == "cp") {
    // Not -L or -H: they copy what links lead to, which may be outside.
    if (!operands({"rRpafvnP", {"--recursive", "--force", "--verbose", "--no-clobber", "--preserve", "--archive"}}) ||
        ops.size() < 2)
      return false;
    const std::vector<std::string> sources(ops.begin(), ops.end() - 1);
    std::vector<std::string> dest;
    if (has_glob(ops.back()) || !expand(ops.back(), dirs, dest)) return false;
    for (const std::string& d : dest) {
      struct stat st {};
      // A file that is there is written in place, keeping its identity; anything else is a new entry.
      const bool file = stat(d.c_str(), &st) == 0 && !S_ISDIR(st.st_mode);
      if (file ? !ordinary_write(d, root) : !removable_path(d, root)) return false;
    }
    return all_removable(sources, dirs, root);
  }
  if (prog == "chmod") {
    if (!operands({"Rvf", {"--recursive", "--verbose"}}) || ops.size() < 2 || !chmod_mode(ops[0])) return false;
    return all_removable(std::vector<std::string>(ops.begin() + 1, ops.end()), dirs, root);
  }
  if (prog == "tee") return operands({"ai", {"--append"}}) && all_writable(ops, dirs, root, true);
  if (prog == "sed") return sed_in_place(w, dirs, root);
  if (prog == "git") return git_change(w, dirs, root);
  return false;
}

}  // namespace ax
