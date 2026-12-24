// /ps, /stop and /diff: the processes the model started, and what has changed, in the conversation or in panes beside it.
#include <algorithm>
#include <charconv>

#include "git_changes.hpp"
#include "repl.hpp"

namespace ax {

namespace {
constexpr size_t kMaxFiles = 200, kMaxText = 8 << 20;

// Everything that changed since the last commit, with colors, for a pager.
std::string diff_text(const std::string& cwd, const GitChanges& changes, const std::atomic<bool>& stop) {
  std::string out = std::string(ansi::bold) + std::to_string(changes.files.size()) + (changes.files.size() == 1 ? " file" : " files") +
                    ansi::reset + "  +" + std::to_string(changes.added) + " −" + std::to_string(changes.removed) +
                    (changes.branch.empty() ? "" : "  on " + visible(changes.branch)) + ansi::dim + "  (q closes this)" + ansi::reset + "\n";
  size_t shown = 0;
  for (const ChangedFile& f : changes.files) {
    if (stop.load() || shown == kMaxFiles || out.size() > kMaxText) break;
    ++shown;
    out += "\n" + std::string(ansi::bold) + f.status + " " + (f.from.empty() ? "" : visible(f.from) + " → ") + visible(f.path) +
           ansi::reset + "\n";
    const FileDiff d = read_file_diff(cwd, f, &stop);
    if (d.binary) out += std::string(ansi::dim) + "a binary file" + ansi::reset + "\n";
    for (const DiffLine& l : d.lines) {
      const char* color = l.kind == '+' ? ansi::green : l.kind == '-' ? ansi::red : l.kind == '~' ? ansi::cyan : "";
      out += color + (l.kind == '~' ? "" : std::string(1, l.kind)) + visible(l.text) + (*color ? ansi::reset : "") + "\n";
    }
    if (d.cut) out += std::string(ansi::dim) + "… the rest of this file's changes isn't shown" + ansi::reset + "\n";
  }
  if (shown < changes.files.size())
    out += "\n" + std::to_string(changes.files.size() - shown) + " more files aren't shown\n";
  return out;
}
}  // namespace

bool Repl::process_command(const std::string& input) {
  const size_t space = input.find_first_of(" \t");
  const std::string name = input.substr(0, space);
  if (name != "/ps" && name != "/stop") return false;
  std::string arg = trim(space == std::string::npos ? "" : input.substr(space));
  Processes& processes = agent_->processes();
  if (name == "/ps" && !arg.empty()) {
    const std::string verb = arg.substr(0, arg.find_first_of(" \t"));
    arg = trim(arg.substr(verb.size()));
    int id = 0;
    const auto [end, ec] = std::from_chars(arg.data(), arg.data() + arg.size(), id);
    if ((verb != "open" && verb != "close") || (!arg.empty() && (ec != std::errc() || end != arg.data() + arg.size()))) {
      warn("use /ps, /ps open [id] or /ps close [id]");
    } else if (!panes_.available()) {
      warn("showing a process in a pane needs Rex, outside tmux and screen");
    } else if (verb == "close" && arg.empty()) {
      if (!panes_.close_logs()) term_.out("no process has a pane\n");
    } else {
      const Processes::Log log = processes.watch(id);
      std::string error;
      if (log.path.empty())
        warn(!arg.empty() ? "no such process, or its output isn't kept any more" : "no processes to show");
      else if (verb == "close")
        panes_.close_log(log.path) ? void() : term_.out("process " + std::to_string(log.id) + " has no pane\n");
      else if (panes_.show_log(log.path, std::to_string(log.id) + ": " + visible(log.command), agent_->config().cwd, error))
        term_.out("process " + std::to_string(log.id) + " is in the pane below\n");
      else
        warn(error);
    }
    return true;
  }
  if (name == "/stop" && !processes.stop(std::atoi(arg.c_str()))) term_.styled(ansi::yellow, "no such process\n");
  const auto lines = processes.list();
  if (lines.empty()) term_.out("no processes running\n");
  for (const auto& l : lines) term_.out(visible(l) + "\n");
  if (!lines.empty() && panes_.available()) term_.styled(ansi::dim, "/ps open <id> shows its output in a pane\n");
  return true;
}

bool Repl::diff_command(const std::string& input) {
  if (input != "/diff") return false;
  if (!panes_.available()) {
    warn("/diff opens a pane, which needs Rex, outside tmux and screen");
    return true;
  }
  const std::string& cwd = agent_->config().cwd;
  const GitChanges changes = read_git_changes(cwd, &g_cancel);
  if (!changes.repo) return warn(changes.error), true;
  if (changes.files.empty()) return term_.out("nothing has changed since the last commit\n"), true;
  const std::string text = diff_text(cwd, changes, g_cancel);
  if (g_cancel.exchange(false)) return true;
  const std::string path = agent_->processes().keep(text, false);
  std::string error;
  if (path.empty()) warn("couldn't save the diff for the pane");
  else if (panes_.show_text(path, "diff", cwd, error)) term_.out("the diff is in the pane on the right\n");
  else warn(error);
  return true;
}

}  // namespace ax
