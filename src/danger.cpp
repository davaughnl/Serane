// Each word of the command is checked, so `x;sudo y` and "sudo" are both seen.
#include "danger.hpp"

#include <algorithm>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ax {
namespace {

using Words = std::vector<std::string>;

// The command as rough words, split on blanks, quotes and shell operators; | ; & are kept as words.
Words rough_words(const std::string& cmd) {
  Words out;
  std::string word;
  auto end_word = [&] {
    if (!word.empty()) out.push_back(std::move(word));
    word.clear();
  };
  for (char c : cmd) {
    static constexpr char kBreaks[] = " \t\n\r;|&()<>`'\"{}";
    if (std::string_view(kBreaks, sizeof kBreaks).find(c) == std::string_view::npos) {  // a NUL breaks words too
      word.push_back(c);
      continue;
    }
    end_word();
    if (c == '|' || c == ';' || c == '&') out.emplace_back(1, c);
  }
  end_word();
  return out;
}

// Whether `match` holds for a word from `from` up to the end of that simple command.
template <class Match>
bool any_argument(const Words& words, size_t from, Match match) {
  for (size_t i = from; i < words.size() && words[i] != "|" && words[i] != ";" && words[i] != "&"; ++i)
    if (match(words[i])) return true;
  return false;
}

// A path that means everything, or the home folder or a system folder.
bool broad_target(const std::string& w) {
  static const std::set<std::string> exact = {
      "/",       "/*",   "~",    "~/",     "~/*",  "$HOME", "${HOME}",  "$HOME/", "$HOME/*", "..",    "../",
      "../*",    "/usr", "/etc", "/bin",   "/var", "/System", "/Library", "/Users", "/home",   "/opt"};
  return exact.count(w) || w.starts_with("/*") ||
         (w.starts_with("../..") && w.find_first_not_of("./") == std::string::npos);
}

}  // namespace

std::string dangerous_reason(const std::string& cmd) {
  static const std::set<std::string> other_user{"sudo", "doas", "su", "pkexec"};
  static const std::set<std::string> disks{"fdisk", "diskutil", "parted"};
  static const std::set<std::string> system{"shutdown", "reboot", "halt",    "launchctl",
                                            "systemctl", "crontab", "csrutil", "nvram"};
  static const std::set<std::string> interpreters{"sh", "bash", "zsh", "python", "python3", "node", "perl", "ruby"};
  static const char* const startup_files[] = {".bashrc",  ".bash_profile", ".zshrc",     ".zprofile",
                                              ".zshenv",  ".profile",      ".ssh/",      "authorized_keys",
                                              ".git/hooks", "LaunchAgents", "LaunchDaemons"};
  if (cmd.find(":(){") != std::string::npos || cmd.find(":() {") != std::string::npos)
    return "starts processes without end";
  const Words words = rough_words(cmd);
  const bool redirects = cmd.find('>') != std::string::npos;
  bool downloads = false, decodes = false;
  for (size_t i = 0; i < words.size(); ++i) {
    const std::string& word = words[i];
    const std::string prog = word.substr(word.rfind('/') + 1);
    const std::string next = i + 1 < words.size() ? words[i + 1] : "";
    if (other_user.count(prog)) return "runs as another user";
    if (prog.starts_with("mkfs") || disks.count(prog)) return "changes disks";
    if (prog == "dd" && any_argument(words, i + 1, [](const std::string& a) { return a.starts_with("of=/dev/"); }))
      return "writes to a device";
    if (system.count(prog)) return "changes how the system runs";
    if (prog == "security" &&
        (next.starts_with("find-") || next.starts_with("dump-") || next.starts_with("export")))
      return "reads the keychain";
    if (prog == "eval") return "runs code built when it runs";
    downloads |= prog == "curl" || prog == "wget";
    decodes |= prog == "base64" || prog == "xxd" || prog == "openssl";
    if (interpreters.count(prog) && i > 0 && words[i - 1] == "|") {
      if (downloads) return "downloads code and runs it";
      if (decodes) return "decodes hidden code and runs it";
    }
    if (prog == "rm" && any_argument(words, i + 1, broad_target)) return "deletes outside the project";
    if ((prog == "chmod" || prog == "chown") && any_argument(words, i + 1, broad_target))
      return "changes permissions outside the project";
    if (prog == "git" && next == "push" && any_argument(words, i + 2, [](const std::string& a) {
          return a == "-f" || a.starts_with("--force") || a == "--mirror" || a == "--delete" || a == "-d" ||
                 (a.size() > 1 && a[0] == '+');
        }))
      return "rewrites or deletes history on a remote";
    // Startup files and keys: a change there runs later, or opens the machine to others.
    if (redirects && std::any_of(std::begin(startup_files), std::end(startup_files),
                                 [&](const char* f) { return word.find(f) != std::string::npos; }))
      return "changes startup files or keys";
  }
  return "";
}

}  // namespace ax
