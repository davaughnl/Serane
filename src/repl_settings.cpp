#include "repl.hpp"

#include <algorithm>

#include "defaults.hpp"
#include "undo.hpp"
#include "util.hpp"

namespace ax {

namespace {

struct Level {
  const char* name;
  const char* about;
};
constexpr Level kEfforts[] = {{"default", "the model's own default"}, {"low", "quick answers"},
                              {"medium", "balanced"},                 {"high", "careful, the usual choice"},
                              {"xhigh", "harder problems"},           {"max", "as much as it can"}};

// Adds a choice that runs `command` with `name`, marking it if it is what is set now.
void add_setting(Choices& choices, const std::string& command, const std::string& name, const std::string& about,
                 bool current) {
  if (current) {
    choices.selected = choices.items.size();
    choices.current = static_cast<long>(choices.items.size());
  }
  choices.items.push_back({name, about, command + " " + name});
}

}  // namespace

bool Repl::restore_choices() {
  Undo& here = agent_->undo();
  const std::unique_ptr<Undo> other = here.elsewhere();
  Undo& undo = other ? *other : here;
  std::string error;
  if (other) term_.out("saved states are for " + visible(undo.root()) + "\n");
  if (!undo.save({"", "", "changes serane didn't make"}, error)) {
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
    const Undo::Point& p = points[i];
    // Empty states are left out, except for the first and last.
    const bool at_an_end = i == 0 || i + 1 == points.size();
    if (p.files == 0 && !at_an_end) continue;
    const std::string short_id = p.id.substr(0, 8);
    const std::string detail = short_id + " · " + std::to_string(p.files) + " files";
    choices.items.push_back({p.what.empty() ? short_id : p.what, detail, "/restore " + p.id});
  }
  if (choices.items.empty()) term_.out("no saved states\n");
  else present_choices(std::move(choices));
  return true;
}

void Repl::approvals_command(const std::string& arg) {
  Config& cfg = agent_->config();
  if (!arg.empty()) {
    if (parse_approval_mode(arg, cfg.approvals)) term_.out("approvals set to " + arg + "\n");
    else warn("use /approvals followed by " + approval_mode_names());
    return;
  }
  if (!present_choices) {
    term_.out("approvals: " + approval_mode_name(cfg.approvals) + "\n");
    for (const ApprovalModeInfo& m : approval_modes()) term_.out("  " + std::string(m.name) + "  " + m.about + "\n");
    term_.out("change with /approvals <mode>\n");
    return;
  }
  Choices choices{"Approvals"};
  choices.subtitle = "What serane may do without asking. Edits can always be undone with /undo.";
  for (const ApprovalModeInfo& m : approval_modes())
    add_setting(choices, "/approvals", m.name, m.about, m.mode == cfg.approvals);
  present_choices(std::move(choices));
}

void Repl::effort_command(const std::string& arg) {
  Config& cfg = agent_->config();
  if (arg.empty()) {
    if (!present_choices) {
      term_.out("reasoning: " + visible(cfg.effort) + "\nlevels: default, low, medium, high, xhigh, max\n"
                "change with /effort <level>; available levels depend on the model\n");
      return;
    }
    Choices choices{"Reasoning effort"};
    choices.subtitle = "How hard the model thinks. Which levels work depends on the model.";
    for (const Level& level : kEfforts)
      add_setting(choices, "/effort", level.name, level.about, cfg.effort == level.name);
    present_choices(std::move(choices));
    return;
  }
  if (std::none_of(std::begin(kEfforts), std::end(kEfforts), [&](const Level& l) { return arg == l.name; })) {
    warn("use /effort followed by default, low, medium, high, xhigh, or max");
    return;
  }
  cfg.effort = arg;
  agent_->save_settings();
  std::string error;
  if (!save_default(cfg.provider, "effort", arg, error)) warn("could not save default effort: " + error);
  term_.out("effort set to " + arg + "\n");
}

bool Repl::settings_command(const std::string& input) {
  const size_t split = input.find_first_of(" \t");
  const std::string name = input.substr(0, split);
  const auto command = name == "/approvals" ? &Repl::approvals_command
                       : name == "/effort" ? &Repl::effort_command
                                           : nullptr;
  if (!command) return false;
  (this->*command)(trimmed(split == std::string::npos ? "" : input.substr(split), " \t"));
  return true;
}

}  // namespace ax
