#include "read_only_commands.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace ax {

namespace {

using Words = std::vector<std::string>;

bool is_digit(char c) { return std::isdigit(static_cast<unsigned char>(c)); }
bool one_of(const std::string& word, const std::set<std::string>& set) { return set.count(word) > 0; }

// ---- sed ----

// Reads a sed script that only chooses which lines to print: p, d, q or =, each after line numbers, $ or
// plain /patterns/. Patterns can't have \ or [, so where they end is never in doubt. Other commands
// can write files (w, s///w) or run programs (e, s///e).
class PrintOnlyScript {
 public:
  explicit PrintOnlyScript(const std::string& script) : script_(script) {}

  bool valid() {
    for (bool any = false;; any = true) {
      skip(" ;");
      if (done()) return any;
      if (!command()) return false;
    }
  }

 private:
  bool done() const { return at_ == script_.size(); }
  void skip(const char* these) {
    while (!done() && script_[at_] && std::strchr(these, script_[at_])) ++at_;
  }
  bool take(char c) {
    if (done() || script_[at_] != c) return false;
    ++at_;
    return true;
  }
  bool number() {
    const size_t start = at_;
    while (!done() && is_digit(script_[at_])) ++at_;
    return at_ > start;
  }
  bool address() {
    if (done()) return false;
    if (take('$')) return true;
    if (script_[at_] != '/') return number();
    const size_t end = script_.find_first_of("/\\[\n", at_ + 1);
    if (end == std::string::npos || script_[end] != '/') return false;
    at_ = end + 1;
    return true;
  }
  // An optional address or range, then one of the letters, up to a ';' or the end.
  bool command() {
    if (address() && take(',') && !(take('+') ? number() : address())) return false;
    skip(" ");
    if (!take('p') && !take('d') && !take('q') && !take('=')) return false;
    skip(" ");
    return done() || script_[at_] == ';';
  }

  const std::string& script_;
  size_t at_ = 0;
};

bool read_only_sed(const Words& w) {
  static const std::set<std::string> quiet = {"-n", "-E", "-nE", "-En"};
  size_t i = 1;
  while (i < w.size() && one_of(w[i], quiet)) ++i;
  if (i < w.size() && (w[i] == "-e" || w[i] == "-ne")) ++i;
  // GNU sed takes options, such as -i, after the files too.
  return i < w.size() && PrintOnlyScript(w[i]).valid() &&
         std::none_of(w.begin() + i + 1, w.end(), [](const std::string& a) { return a.empty() || a[0] == '-'; });
}

// ---- options ----

// The options a program may be given without approval. Anything else asks, so
// an option we don't know about can never run a program or write a file.
struct SafeOptions {
  // Letters allowed after a single dash. Every letter of the word must be here,
  // including any attached value: whether -xy means "-x -y" or "-x with value y"
  // varies by platform, and this is safe either way.
  std::string letters;
  std::set<std::string> words;  // allowed exactly (before any '='), e.g. "--files" or find's "-name"
  bool any = false;             // no option of this program is risky
};

struct Row {
  const char* programs;  // separated by spaces, like the words
  const char* letters;
  const char* words;
};

// Programs with no risky option at all.
constexpr const char* kAnyOption = "ls pwd echo true false type uname whoami id ps sw_vers sleep free uptime nproc lsblk "
                                   "lscpu last w who";

// Left out on purpose: sort -o/-T/--compress-program, tree -o/-R/-H, file -C/-z,
// diff -l (runs pr), rg --pre/--hostname-bin/-z, fd -x/-X/-l, printf -v.
constexpr Row kOptions[] = {
    {"printf", "", ""},
    {"hostname", "fs", ""},
    {"date", "uIR", ""},
    {"cat", "nbetvsuAET", ""},
    {"head", "ncqv",
     "--lines --bytes"},
    {"tail", "ncqvrfF",
     "--lines --bytes"},
    {"wc", "lwcmL", ""},
    {"nl", "abdfhilnpstvw", ""},
    {"cut", "bcdfns", ""},
    {"tr", "cCdsu", ""},
    {"uniq", "cdfisu", ""},
    {"sort", "bcdfghikMnrRstuVz",
     "--reverse --numeric-sort --human-numeric-sort --unique --key --field-separator --version-sort"},
    {"column", "tsnc", ""},
    {"basename", "asz", ""},
    {"dirname", "z", ""},
    {"realpath", "emqsz", ""},
    {"readlink", "efmn", ""},
    {"which", "as", ""},
    {"whereis", "bms", ""},
    {"stat", "cfFlLnrstx",
     "--format --printf"},
    {"du", "acdghHkLmPsx",
     "--max-depth --summarize --human-readable"},
    {"df", "ahiklmPtT", ""},
    {"file", "bhiIL",
     "--brief --mime --mime-type"},
    {"tree", "aCdDfghiILnpPsu",
     "--dirsfirst --gitignore --noreport --du --prune --filelimit"},
    {"cmp", "bilns", ""},
    {"diff", "abBcCiNqrstuUwy",
     "--brief --recursive --unified --color --ignore-all-space"},
    {"md5", "qr", ""},
    {"md5sum sha256sum", "bct", ""},
    {"jq", "acCejMnrsS",
     "--raw-output --compact-output --slurp --null-input --exit-status --sort-keys --tab --arg --argjson"},
    {"grep egrep fgrep", "aABcCeEFGhHiIlLmnoPqrRsvwxy",
     "--include --exclude --exclude-dir --color --colour --line-number --ignore-case --recursive --count "
     "--files-with-matches --files-without-match --only-matching --extended-regexp --fixed-strings --perl-regexp "
     "--word-regexp --invert-match --max-count --context --after-context --before-context --no-filename "
     "--with-filename --regexp"},
    {"rg", "aABcCeFgHiIlLmMnNopPqrsStTuUvwx",
     "--files --hidden --no-ignore --no-ignore-vcs --glob --iglob --type --type-not --type-list --line-number "
     "--no-line-number --ignore-case --smart-case --case-sensitive --word-regexp --invert-match --count "
     "--count-matches --files-with-matches --files-without-match --only-matching --fixed-strings --regexp --context "
     "--after-context --before-context --heading --no-heading --with-filename --no-filename --max-count --max-depth "
     "--max-columns --multiline --pcre2 --json --sort --stats --color --column --vimgrep --trim --null --no-messages "
     "--replace"},
    {"fd", "adeEgHiILpst",
     "--hidden --no-ignore --glob --extension --exclude --type --max-depth --absolute-path --full-path --fixed-strings "
     "--ignore-case --case-sensitive"},
    // About the machine. Left out on purpose: ss -K (closes connections), -D and -F, dmesg -c/-C/-D/-E/-n,
    // journalctl --vacuum-*, --rotate, --flush, --sync and --relinquish-var, netstat -r's changes on macOS.
    {"ss", "aehilmnoprstuwx46", ""},
    {"dmesg", "HTkxelPtu",
     "--ctime --level --facility --human --nopager"},
    {"journalctl", "abefgknNopqrtuxSUF",
     "--unit --since --until --lines --no-pager --boot --list-boots --priority --grep --output --reverse --dmesg "
     "--catalog --identifier --disk-usage --quiet --all --no-hostname --user --system --follow --full"},
    {"systemctl", "alnpqtr",
     "--no-pager --all --lines --type --state --failed --full --no-legend --plain --quiet --user --system --reverse "
     "--output"},
    {"docker", "afnqst",
     "--all --filter --format --no-trunc --quiet --tail --since --until --timestamps --size --latest --last"},
    {"nginx", "tvVq", ""},
    {"find", "",
     "-name -iname -path -ipath -wholename -iwholename -regex -iregex -type -maxdepth -mindepth -size -mtime -mmin "
     "-newer -empty -perm -user -group -links -not -and -or -a -o -true -false -print -print0 -ls -prune -quit -depth "
     "-xdev -mount -follow -readable -writable -executable -H -L -P -E"},
    // Shared by the read-only subcommands. Not here: -o, --output, -O,
    // --open-files-in-pager, --ext-diff.
    {"git", "abBcCdDeEFghHiIlLmMnpPqrsStuUvwWxzAG",
     "--no-pager --stat --shortstat --numstat --name-only --name-status --summary --cached --staged --patch --no-patch "
     "--unified --color --no-color --word-diff --color-words --ignore-all-space --ignore-space-change "
     "--ignore-blank-lines --diff-filter --find-renames --merge-base --exit-code --quiet --check --oneline --graph "
     "--decorate --no-decorate --all --branches --remotes --tags --format --pretty --date --abbrev-commit --abbrev "
     "--since --until --after --before --author --committer --grep --follow --first-parent --merges --no-merges "
     "--reverse --max-count --skip --not --short --branch --show-stash --porcelain --long --ignored --untracked-files "
     "--others --modified --deleted --stage --exclude-standard --full-name --line-number --ignore-case --word-regexp "
     "--count --files-with-matches --extended-regexp --fixed-strings --perl-regexp --show-toplevel --show-prefix "
     "--abbrev-ref --git-dir --is-inside-work-tree --verify --symbolic-full-name --always --dirty --match "
     "--line-porcelain --numbered --email --list --show-current"},
};

std::vector<std::string> split(const char* list) {
  std::istringstream in(list);
  std::vector<std::string> out;
  for (std::string item; in >> item;) out.push_back(std::move(item));
  return out;
}

const SafeOptions* safe_options(const std::string& program) {
  static const std::map<std::string, SafeOptions> table = [] {
    std::map<std::string, SafeOptions> t;
    for (const std::string& name : split(kAnyOption)) t[name].any = true;
    for (const Row& row : kOptions) {
      const std::vector<std::string> words = split(row.words);
      for (const std::string& name : split(row.programs)) t[name] = {row.letters, {words.begin(), words.end()}};
    }
    return t;
  }();
  const auto it = table.find(program);
  return it == table.end() ? nullptr : &it->second;
}

bool option_allowed(const SafeOptions& safe, const std::string& word) {
  if (safe.any || word.size() < 2 || word[0] != '-' || word == "--") return true;
  if (safe.words.count(word.substr(0, word.find('=')))) return true;
  // Otherwise only allowed letters, plus digits and punctuation such as -20, -t: or -f1,2.
  return word[1] != '-' && std::all_of(word.begin() + 1, word.end(), [&](unsigned char c) {
    return c < 0x80 && (!std::isalpha(c) || safe.letters.find(static_cast<char>(c)) != std::string::npos);
  });
}

// Words after "--" are checked too: it may really be the value of an option before it.
bool options_allowed(const std::string& program, const SafeOptions& safe, const Words& w) {
  return std::all_of(w.begin() + 1, w.end(), [&](const std::string& word) {
    // find's -10k and -7 are values: none of its actions start with a digit.
    if (program == "find" && word.size() > 1 && word[0] == '-' && is_digit(word[1])) return true;
    return option_allowed(safe, word);
  });
}

// ---- programs whose plain arguments can write or change something ----

// A second file is the output, even one named like an option.
bool uniq_only_reads(const Words& w) {
  for (size_t i = 1; i + 1 < w.size(); ++i)
    if (w[i] == "--" || w[i] == "-" || w[i][0] != '-') return false;
  return true;
}

// A plain argument sets the name (hostname) or the clock (date, where +FORMAT only prints).
bool sets_nothing(const Words& w, bool formats) {
  return std::all_of(w.begin() + 1, w.end(), [&](const std::string& a) {
    return !a.empty() && (a[0] == '-' || (formats && a[0] == '+'));
  });
}

bool hostname_only_reads(const Words& w) { return sets_nothing(w, false); }
bool date_only_reads(const Words& w) { return sets_nothing(w, true); }

// The verb comes first, so an option's value is never taken for it.
bool systemctl_only_reads(const Words& w) {
  static const std::set<std::string> verbs = {"status", "is-active", "is-enabled", "is-failed", "is-system-running",
                                              "list-units", "list-unit-files", "list-timers", "list-sockets",
                                              "list-dependencies", "cat"};
  if (w.size() == 1) return true;
  if (w[1] == "--failed" || w[1] == "--version") return w.size() == 2;
  return one_of(w[1], verbs);
}

bool docker_only_reads(const Words& w) {
  static const std::set<std::string> verbs = {"ps", "logs", "images", "version", "info", "port", "top"};
  return w.size() == 1 || one_of(w[1], verbs);
}

// Without one of these it starts the server; -c could name any file to load modules from.
bool nginx_only_reads(const Words& w) {
  static const std::set<std::string> tests = {"-t", "-v", "-V", "-tq"};
  return w.size() == 2 && one_of(w[1], tests);
}

bool git_only_reads(const Words& w) {
  static const std::set<std::string> reading = {"status", "diff", "log", "show", "blame", "ls-files", "rev-parse",
                                                "describe", "shortlog", "grep", "ls-tree", "cat-file"};
  // These only with options that list.
  static const std::map<std::string, std::set<std::string>> listing = {
      {"branch", {"-a", "-r", "-v", "-vv", "--list", "--show-current", "--all"}},
      {"remote", {"-v"}},
      {"tag", {"-l", "--list"}}};
  size_t i = 1;
  while (i < w.size() && w[i] == "--no-pager") ++i;
  if (i >= w.size()) return false;
  const std::string& sub = w[i];
  if (one_of(sub, reading)) return true;
  if (sub == "stash") return i + 2 == w.size() && w[i + 1] == "list";
  const auto allowed = listing.find(sub);
  return allowed != listing.end() &&
         std::all_of(w.begin() + i + 1, w.end(), [&](const std::string& a) { return one_of(a, allowed->second); });
}

// Whether the arguments of a program with safe options only read too.
bool arguments_only_read(const std::string& program, const Words& w) {
  static const std::map<std::string, bool (*)(const Words&)> checks = {
      {"uniq", uniq_only_reads},           {"hostname", hostname_only_reads}, {"date", date_only_reads},
      {"systemctl", systemctl_only_reads}, {"docker", docker_only_reads},     {"nginx", nginx_only_reads},
      {"git", git_only_reads}};
  const auto it = checks.find(program);
  return it == checks.end() || it->second(w);
}

// The program a first word runs, or "" for one in a folder that isn't the system's: ./ls is the
// workspace's program, not ls.
std::string program_name(const std::string& word) {
  static const std::set<std::string> system_dirs = {"/bin", "/usr/bin", "/sbin", "/usr/sbin"};
  const size_t slash = word.rfind('/');
  if (slash == std::string::npos) return word;
  return one_of(word.substr(0, slash), system_dirs) ? word.substr(slash + 1) : "";
}

}  // namespace

bool read_only_segment(const std::vector<std::string>& w) {
  if (w.empty()) return false;
  const std::string program = program_name(w[0]);
  if (program == "sed") return read_only_sed(w);
  // Changes nothing by itself. can_auto_run() checks where it goes, since later paths depend on it.
  if (w[0] == "cd") return w.size() == 2 && !w[1].empty() && w[1][0] != '-';
  const SafeOptions* safe = safe_options(program);
  return safe && options_allowed(program, *safe, w) && arguments_only_read(program, w);
}

}  // namespace ax
