#include "repl.hpp"

#include <algorithm>

#include "defaults.hpp"
#include "undo.hpp"

namespace ax {

bool Repl::restore_choices() {
  Undo& here = agent_->undo();
  const std::unique_ptr<Undo> other = here.elsewhere();
  Undo& undo = other ? *other : here;
  std::string error;
  if (other) term_.out("saved states are for " + visible(undo.root()) + "\n");
  if (!undo.save({"", "", "changes pikachu didn't make"}, error)) {
    warn("the current files aren't saved: " + error);
    return true;
  }
  std::vector<Undo::Point> points;
  if (!undo.list(points, error)) {
    warn("can't list saved states: " + error);
    return true;
  }
  Choices choices{"Restore files to a saved state"};
  for (size_t i = 0; i < points.size(); ++i) {
    const auto& p = points[i];
    if (p.files == 0 && i > 0 && i + 1 < points.size()) continue;
    choices.items.push_back({p.what.empty() ? p.id.substr(0, 8) : p.what,
                             p.id.substr(0, 8) + " · " + std::to_string(p.files) + " files", "/restore " + p.id});
  }
  if (choices.items.empty()) term_.out("no saved states\n");
  else present_choices(std::move(choices));
  return true;
}

bool Repl::settings_command(const std::string& input) {
  const size_t split = input.find_first_of(" \t");
  const std::string name = input.substr(0, split);
  if (name != "/effort" && name != "/approvals") return false;
  std::string arg = split == std::string::npos ? "" : input.substr(split + 1);
  const size_t first = arg.find_first_not_of(" \t");
  arg = first == std::string::npos ? "" : arg.substr(first, arg.find_last_not_of(" \t") - first + 1);
  Config& cfg = agent_->config();

  if (name == "/approvals") {
    if (arg.empty()) {
      if (present_choices) {
        Choices choices{"Approvals"};
        choices.subtitle = "What pikachu may do without asking. Edits can always be undone with /undo.";
        const auto& modes = approval_modes();
        for (size_t i = 0; i < modes.size(); ++i) {
          if (modes[i].mode == cfg.approvals) choices.selected = i, choices.current = static_cast<long>(i);
          choices.items.push_back({modes[i].name, modes[i].about, std::string("/approvals ") + modes[i].name});
        }
        present_choices(std::move(choices));
        return true;
      }
      term_.out("approvals: " + approval_mode_name(cfg.approvals) + "\n");
      for (const ApprovalModeInfo& m : approval_modes()) term_.out("  " + std::string(m.name) + "  " + m.about + "\n");
      term_.out("change with /approvals <mode>\n");
    } else if (!parse_approval_mode(arg, cfg.approvals)) {
      warn("use /approvals followed by ask, read, auto or yolo");
    } else {
      term_.out("approvals set to " + arg + "\n");
    }
    return true;
  }

  if (name == "/effort") {
    static const std::vector<std::string> levels = {"default", "low", "medium", "high", "xhigh", "max"};
    if (arg.empty()) {
      if (present_choices) {
        Choices choices{"Reasoning effort"};
        choices.subtitle = "How hard the model thinks. Which levels work depends on the model.";
        static const std::vector<std::string> about = {"the model's own default", "quick answers", "balanced",
                                                       "careful, the usual choice", "harder problems", "as much as it can"};
        for (size_t i = 0; i < levels.size(); ++i) {
          if (levels[i] == cfg.effort) choices.selected = i, choices.current = static_cast<long>(i);
          choices.items.push_back({levels[i], about[i], "/effort " + levels[i]});
        }
        present_choices(std::move(choices));
        return true;
      }
      term_.out("reasoning: " + visible(cfg.effort) + "\nlevels: default, low, medium, high, xhigh, max\n"
                "change with /effort <level>; available levels depend on the model\n");
    } else if (std::find(levels.begin(), levels.end(), arg) == levels.end()) {
      warn("use /effort followed by default, low, medium, high, xhigh, or max");
    } else {
      cfg.effort = arg;
      agent_->save_settings();
      std::string error;
      if (!save_default(cfg.provider, "effort", arg, error)) warn("could not save default effort: " + error);
      term_.out("effort set to " + arg + "\n");
    }
    return true;
  }
  return false;
}

}  // namespace ax
