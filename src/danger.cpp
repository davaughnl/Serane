// Commands that always ask, whatever "always" rules allow, and why.
#include "danger.hpp"

#include <cstring>
#include <set>
#include <vector>

namespace ax {

namespace {

// The command as rough words: split on blanks, quotes and shell operators, so `x;sudo y` and "sudo" both show.
std::vector<std::string> rough_words(const std::string& cmd) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : cmd) {
    if (std::strchr(" \t\n\r;|&()<>`'\"{}", c)) {
      if (!cur.empty()) out.push_back(cur), cur.clear();
      if (c == '|' || c == ';' || c == '&') out.push_back(std::string(1, c));
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

std::string base(const std::string& w) {
  const size_t slash = w.rfind('/');
  return slash == std::string::npos ? w : w.substr(slash + 1);
}

bool starts(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

// A path that means everything, or the home folder or a system folder.
bool broad_target(const std::string& w) {
  static const std::set<std::string> exact = {"/",     "/*",      "~",       "~/",        "~/*",   "$HOME", "${HOME}",
                                              "$HOME/", "$HOME/*", "..",     "../",       "../*",  "/usr",  "/etc",
                                              "/bin",  "/var",    "/System", "/Library",  "/Users", "/home", "/opt"};
  return exact.count(w) > 0 || starts(w, "/*") || (starts(w, "../..") && w.find_first_not_of("./") == std::string::npos);
}

}  // namespace

std::string dangerous_reason(const std::string& cmd) {
  if (cmd.find(":(){") != std::string::npos || cmd.find(":() {") != std::string::npos) return "starts processes without end";
  const std::vector<std::string> w = rough_words(cmd);
  bool downloads = false, decodes = false;
  for (size_t i = 0; i < w.size(); ++i) {
    const std::string prog = base(w[i]);
    const std::string next = i + 1 < w.size() ? w[i + 1] : "";
    if (prog == "sudo" || prog == "doas" || prog == "su" || prog == "pkexec") return "runs as another user";
    if (starts(prog, "mkfs") || prog == "fdisk" || prog == "diskutil" || prog == "parted")
      return "changes disks";
    if (prog == "dd")
      for (size_t k = i + 1; k < w.size() && w[k] != "|" && w[k] != ";" && w[k] != "&"; ++k)
        if (starts(w[k], "of=/dev/")) return "writes to a device";
    if (prog == "shutdown" || prog == "reboot" || prog == "halt" || prog == "launchctl" || prog == "systemctl" ||
        prog == "crontab" || prog == "csrutil" || prog == "nvram")
      return "changes how the system runs";
    if (prog == "security" && (starts(next, "find-") || starts(next, "dump-") || starts(next, "export")))
      return "reads the keychain";
    if (prog == "eval") return "runs code built when it runs";
    if (prog == "curl" || prog == "wget") downloads = true;
    if (prog == "base64" || prog == "xxd" || prog == "openssl") decodes = true;
    if ((prog == "sh" || prog == "bash" || prog == "zsh" || prog == "python" || prog == "python3" || prog == "node" ||
         prog == "perl" || prog == "ruby") &&
        i > 0 && w[i - 1] == "|") {
      if (downloads) return "downloads code and runs it";
      if (decodes) return "decodes hidden code and runs it";
    }
    if (prog == "rm") {
      for (size_t k = i + 1; k < w.size() && w[k] != "|" && w[k] != ";" && w[k] != "&"; ++k)
        if (broad_target(w[k])) return "deletes outside the project";
    }
    if ((prog == "chmod" || prog == "chown") && i + 1 < w.size())
      for (size_t k = i + 1; k < w.size() && w[k] != "|" && w[k] != ";" && w[k] != "&"; ++k)
        if (broad_target(w[k])) return "changes permissions outside the project";
    if (prog == "git" && next == "push")
      for (size_t k = i + 2; k < w.size() && w[k] != "|" && w[k] != ";" && w[k] != "&"; ++k)
        if (w[k] == "-f" || starts(w[k], "--force") || w[k] == "--mirror" || w[k] == "--delete" || w[k] == "-d" ||
            (w[k].size() > 1 && w[k][0] == '+'))
          return "rewrites or deletes history on a remote";
    // Startup files and keys: a change there runs later, or opens the machine to others.
    for (const char* f : {".bashrc", ".bash_profile", ".zshrc", ".zprofile", ".zshenv", ".profile", ".ssh/", "authorized_keys",
                          ".git/hooks", "LaunchAgents", "LaunchDaemons"})
      if (w[i].find(f) != std::string::npos && cmd.find('>') != std::string::npos) return "changes startup files or keys";
  }
  return "";
}

}  // namespace ax
