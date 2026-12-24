// Programs, and their options, that only read: what runs without asking in every mode.
#include "read_only_commands.hpp"

#include <cctype>
#include <cstring>
#include <map>
#include <set>

namespace ax {

namespace {

// Whether a sed script only chooses which lines to print: p, d, q or =, each after line numbers, $ or
// plain /patterns/. Patterns can't have \ or [, so where they end is never in doubt. Other commands
// can write files (w, s///w) or run programs (e, s///e).
bool sed_only_prints(const std::string& script) {
  size_t i = 0;
  auto digits = [&] {
    const size_t start = i;
    while (i < script.size() && std::isdigit(static_cast<unsigned char>(script[i]))) ++i;
    return i > start;
  };
  auto address = [&] {
    if (i >= script.size()) return false;
    if (script[i] == '$') return ++i, true;
    if (script[i] != '/') return digits();
    const size_t end = script.find_first_of("/\\[\n", i + 1);
    if (end == std::string::npos || script[end] != '/') return false;
    i = end + 1;
    return true;
  };
  auto blanks = [&] { while (i < script.size() && script[i] == ' ') ++i; };
  bool any = false;
  for (;;) {
    while (i < script.size() && (script[i] == ' ' || script[i] == ';')) ++i;
    if (i == script.size()) return any;
    if (address() && i < script.size() && script[i] == ',') {
      ++i;
      if (i < script.size() && script[i] == '+') {
        ++i;
        if (!digits()) return false;
      } else if (!address()) {
        return false;
      }
    }
    blanks();
    if (i == script.size() || !std::strchr("pdq=", script[i])) return false;
    ++i;
    blanks();
    if (i < script.size() && script[i] != ';') return false;
    any = true;
  }
}

bool read_only_sed(const std::vector<std::string>& w) {
  size_t i = 1;
  while (i < w.size() && (w[i] == "-n" || w[i] == "-E" || w[i] == "-nE" || w[i] == "-En")) ++i;
  if (i < w.size() && (w[i] == "-e" || w[i] == "-ne")) ++i;
  if (i >= w.size() || !sed_only_prints(w[i])) return false;
  for (++i; i < w.size(); ++i)  // GNU sed takes options, such as -i, after the files too
    if (w[i].empty() || w[i][0] == '-') return false;
  return true;
}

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

const SafeOptions* safe_options(const std::string& prog) {
  // Left out on purpose: sort -o/-T/--compress-program, tree -o/-R/-H, file -C/-z,
  // diff -l (runs pr), rg --pre/--hostname-bin/-z, fd -x/-X/-l, printf -v.
  static const std::map<std::string, SafeOptions> table = [] {
    std::map<std::string, SafeOptions> t;
    for (const char* prog : {"ls", "pwd", "echo", "true", "false", "type", "uname", "whoami", "id", "ps", "sw_vers", "sleep"})
      t[prog].any = true;
    t["printf"] = {};
    t["hostname"] = {"fs", {}};
    t["date"] = {"uIR", {}};
    t["cat"] = {"nbetvsuAET", {}};
    t["head"] = {"ncqv", {"--lines", "--bytes"}};
    t["tail"] = {"ncqvrfF", {"--lines", "--bytes"}};
    t["wc"] = {"lwcmL", {}};
    t["nl"] = {"abdfhilnpstvw", {}};
    t["cut"] = {"bcdfns", {}};
    t["tr"] = {"cCdsu", {}};
    t["uniq"] = {"cdfisu", {}};
    t["sort"] = {"bcdfghikMnrRstuVz", {"--reverse", "--numeric-sort", "--human-numeric-sort", "--unique", "--key",
                                       "--field-separator", "--version-sort"}};
    t["column"] = {"tsnc", {}};
    t["basename"] = {"asz", {}};
    t["dirname"] = {"z", {}};
    t["realpath"] = {"emqsz", {}};
    t["readlink"] = {"efmn", {}};
    t["which"] = {"as", {}};
    t["whereis"] = {"bms", {}};
    t["stat"] = {"cfFlLnrstx", {"--format", "--printf"}};
    t["du"] = {"acdghHkLmPsx", {"--max-depth", "--summarize", "--human-readable"}};
    t["df"] = {"ahiklmPtT", {}};
    t["file"] = {"bhiIL", {"--brief", "--mime", "--mime-type"}};
    t["tree"] = {"aCdDfghiILnpPsu", {"--dirsfirst", "--gitignore", "--noreport", "--du", "--prune", "--filelimit"}};
    t["cmp"] = {"bilns", {}};
    t["diff"] = {"abBcCiNqrstuUwy", {"--brief", "--recursive", "--unified", "--color", "--ignore-all-space"}};
    t["md5"] = {"qr", {}};
    t["md5sum"] = t["sha256sum"] = {"bct", {}};
    t["jq"] = {"acCejMnrsS", {"--raw-output", "--compact-output", "--slurp", "--null-input", "--exit-status",
                              "--sort-keys", "--tab", "--arg", "--argjson"}};
    t["grep"] = t["egrep"] = t["fgrep"] = {
        "aABcCeEFGhHiIlLmnoPqrRsvwxy",
        {"--include", "--exclude", "--exclude-dir", "--color", "--colour", "--line-number", "--ignore-case",
         "--recursive", "--count", "--files-with-matches", "--files-without-match", "--only-matching",
         "--extended-regexp", "--fixed-strings", "--perl-regexp", "--word-regexp", "--invert-match", "--max-count",
         "--context", "--after-context", "--before-context", "--no-filename", "--with-filename", "--regexp"}};
    t["rg"] = {
        "aABcCeFgHiIlLmMnNopPqrsStTuUvwx",
        {"--files", "--hidden", "--no-ignore", "--no-ignore-vcs", "--glob", "--iglob", "--type", "--type-not",
         "--type-list", "--line-number", "--no-line-number", "--ignore-case", "--smart-case", "--case-sensitive",
         "--word-regexp", "--invert-match", "--count", "--count-matches", "--files-with-matches",
         "--files-without-match", "--only-matching", "--fixed-strings", "--regexp", "--context", "--after-context",
         "--before-context", "--heading", "--no-heading", "--with-filename", "--no-filename", "--max-count",
         "--max-depth", "--max-columns", "--multiline", "--pcre2", "--json", "--sort", "--stats", "--color",
         "--column", "--vimgrep", "--trim", "--null", "--no-messages", "--replace"}};
    t["fd"] = {"adeEgHiILpst",
               {"--hidden", "--no-ignore", "--glob", "--extension", "--exclude", "--type", "--max-depth",
                "--absolute-path", "--full-path", "--fixed-strings", "--ignore-case", "--case-sensitive"}};
    // About the machine. Left out on purpose: ss -K (closes connections), -D and -F, dmesg -c/-C/-D/-E/-n,
    // journalctl --vacuum-*, --rotate, --flush, --sync and --relinquish-var, netstat -r's changes on macOS.
    for (const char* prog : {"free", "uptime", "nproc", "lsblk", "lscpu", "last", "w", "who"}) t[prog].any = true;
    t["ss"] = {"aehilmnoprstuwx46", {}};
    t["dmesg"] = {"HTkxelPtu", {"--ctime", "--level", "--facility", "--human", "--nopager"}};
    t["journalctl"] = {"abefgknNopqrtuxSUF",
                       {"--unit", "--since", "--until", "--lines", "--no-pager", "--boot", "--list-boots", "--priority", "--grep",
                        "--output", "--reverse", "--dmesg", "--catalog", "--identifier", "--disk-usage", "--quiet", "--all",
                        "--no-hostname", "--user", "--system", "--follow", "--full"}};
    t["systemctl"] = {"alnpqtr", {"--no-pager", "--all", "--lines", "--type", "--state", "--failed", "--full", "--no-legend", "--plain",
                                  "--quiet", "--user", "--system", "--reverse", "--output"}};
    t["docker"] = {"afnqst", {"--all", "--filter", "--format", "--no-trunc", "--quiet", "--tail", "--since", "--until",
                              "--timestamps", "--size", "--latest", "--last"}};
    t["nginx"] = {"tvVq", {}};
    t["find"] = {"",
                 {"-name", "-iname", "-path", "-ipath", "-wholename", "-iwholename", "-regex", "-iregex", "-type",
                  "-maxdepth", "-mindepth", "-size", "-mtime", "-mmin", "-newer", "-empty", "-perm", "-user",
                  "-group", "-links", "-not", "-and", "-or", "-a", "-o", "-true", "-false", "-print", "-print0",
                  "-ls", "-prune", "-quit", "-depth", "-xdev", "-mount", "-follow", "-readable", "-writable",
                  "-executable", "-H", "-L", "-P", "-E"}};
    // Shared by the read-only subcommands. Not here: -o, --output, -O,
    // --open-files-in-pager, --ext-diff.
    t["git"] = {
        "abBcCdDeEFghHiIlLmMnpPqrsStuUvwWxzAG",
        {"--no-pager", "--stat", "--shortstat", "--numstat", "--name-only", "--name-status", "--summary", "--cached",
         "--staged", "--patch", "--no-patch", "--unified", "--color", "--no-color", "--word-diff", "--color-words",
         "--ignore-all-space", "--ignore-space-change", "--ignore-blank-lines", "--diff-filter", "--find-renames",
         "--merge-base", "--exit-code", "--quiet", "--check", "--oneline", "--graph", "--decorate", "--no-decorate",
         "--all", "--branches", "--remotes", "--tags", "--format", "--pretty", "--date", "--abbrev-commit",
         "--abbrev", "--since", "--until", "--after", "--before", "--author", "--committer", "--grep", "--follow",
         "--first-parent", "--merges", "--no-merges", "--reverse", "--max-count", "--skip", "--not", "--short",
         "--branch", "--show-stash", "--porcelain", "--long", "--ignored", "--untracked-files", "--others",
         "--modified", "--deleted", "--stage", "--exclude-standard", "--full-name", "--line-number",
         "--ignore-case", "--word-regexp", "--count", "--files-with-matches", "--extended-regexp",
         "--fixed-strings", "--perl-regexp", "--show-toplevel", "--show-prefix", "--abbrev-ref", "--git-dir",
         "--is-inside-work-tree", "--verify", "--symbolic-full-name", "--always", "--dirty", "--match", "--name-status",
         "--line-porcelain", "--numbered", "--email", "--list", "--show-current"}};
    return t;
  }();
  auto it = table.find(prog);
  return it == table.end() ? nullptr : &it->second;
}

bool option_allowed(const SafeOptions& safe, const std::string& word) {
  if (safe.any || word.size() < 2 || word[0] != '-' || word == "--") return true;
  if (safe.words.count(word.substr(0, word.find('=')))) return true;
  if (word[1] == '-') return false;
  for (size_t i = 1; i < word.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(word[i]);
    if (c >= 0x80) return false;
    if (std::isalpha(c) && safe.letters.find(static_cast<char>(c)) == std::string::npos) return false;
  }
  return true;  // only allowed letters, plus digits and punctuation such as -20, -t: or -f1,2
}

}  // namespace

bool read_only_segment(const std::vector<std::string>& w) {
  if (w.empty()) return false;
  std::string prog = w[0];
  if (size_t slash = prog.rfind('/'); slash != std::string::npos) {
    std::string dir = prog.substr(0, slash);
    if (dir != "/bin" && dir != "/usr/bin" && dir != "/sbin" && dir != "/usr/sbin") return false;  // ./ls is the workspace's program, not ls
    prog = prog.substr(slash + 1);
  }
  if (prog == "sed") return read_only_sed(w);
  // Changes nothing by itself. can_auto_run() checks where it goes, since later paths depend on it.
  if (w[0] == "cd") return w.size() == 2 && !w[1].empty() && w[1][0] != '-';
  const SafeOptions* safe = safe_options(prog);
  if (!safe) return false;
  // Words after "--" are checked too: it may really be the value of an option before it.
  for (size_t i = 1; i < w.size(); ++i) {
    // find's -10k and -7 are values: none of its actions start with a digit.
    bool find_number = prog == "find" && w[i].size() > 1 && w[i][0] == '-' &&
                       std::isdigit(static_cast<unsigned char>(w[i][1]));
    if (!find_number && !option_allowed(*safe, w[i])) return false;
  }

  // Programs whose plain arguments can write or change something.
  if (prog == "uniq") {  // a second file is the output, even one named like an option
    for (size_t i = 1; i < w.size(); ++i)
      if ((w[i] == "--" || w[i] == "-" || w[i][0] != '-') && i + 1 != w.size()) return false;
  }
  if (prog == "hostname" || prog == "date") {  // a plain argument sets the name or the clock
    for (size_t i = 1; i < w.size(); ++i)
      if (w[i].empty() || (w[i][0] != '-' && !(prog == "date" && w[i][0] == '+'))) return false;
  }
  if (prog == "systemctl" || prog == "docker") {  // the verb comes first, so an option's value is never taken for it
    static const std::set<std::string> service = {"status", "is-active", "is-enabled", "is-failed", "is-system-running", "list-units",
                                                  "list-unit-files", "list-timers", "list-sockets", "list-dependencies", "cat"};
    static const std::set<std::string> container = {"ps", "logs", "images", "version", "info", "port", "top"};
    if (w.size() == 1) return true;
    if (prog == "systemctl" && (w[1] == "--failed" || w[1] == "--version")) return w.size() == 2;
    return (prog == "systemctl" ? service : container).count(w[1]) > 0;
  }
  if (prog == "nginx")  // without one of these it starts the server; -c could name any file to load modules from
    return w.size() == 2 && (w[1] == "-t" || w[1] == "-v" || w[1] == "-V" || w[1] == "-tq");
  if (prog == "git") {
    size_t i = 1;
    while (i < w.size() && w[i] == "--no-pager") ++i;
    if (i >= w.size()) return false;
    const std::string& sub = w[i];
    static const std::set<std::string> git_ro = {"status", "diff", "log", "show", "blame", "ls-files", "rev-parse",
                                                 "describe", "shortlog", "grep", "ls-tree", "cat-file"};
    if (git_ro.count(sub)) return true;
    // Listing forms only.
    auto only = [&](std::initializer_list<const char*> ok) {
      for (size_t j = i + 1; j < w.size(); ++j) {
        bool fine = false;
        for (const char* o : ok) fine = fine || w[j] == o;
        if (!fine) return false;
      }
      return true;
    };
    if (sub == "branch") return only({"-a", "-r", "-v", "-vv", "--list", "--show-current", "--all"});
    if (sub == "remote") return only({"-v"});
    if (sub == "tag") return only({"-l", "--list"});
    if (sub == "stash") return i + 2 == w.size() && w[i + 1] == "list";
    return false;
  }
  return true;
}

}  // namespace ax
