#include "team_cli.hpp"

#include <filesystem>
#include <memory>

#include "agent.hpp"
#include "mcp.hpp"
#include "term_ui.hpp"

namespace ax {

bool load_team_files(const std::string& cwd, Term& term, bool may_ask, TeamConfig& team) {
  std::error_code ec;
  const std::string project = project_team_file(cwd);
  bool project_ok = project_trusted(cwd);
  if (!project_ok && may_ask && std::filesystem::exists(project, ec)) {
    term.styled(ansi::yellow, project + " sets up team mode: which providers and models run tasks, and their tools\n");
    discard_pending_input();
    term.styled(ansi::dim, "  Trust this folder? [y/N] ");
    std::string ans;
    const ReadResult r = read_line(ans);
    term.mark_line_start();
    if (r == ReadResult::Line && (ans == "y" || ans == "Y" || ans == "yes")) {
      trust_project(cwd);
      project_ok = true;
    }
  }
  std::string skipped, error;
  if (!load_team(cwd, project_ok, team, skipped, error)) {
    term.styled(ansi::red, "error: " + visible(error) + "\n");
    return false;
  }
  if (!skipped.empty()) term.styled(ansi::yellow, "skipping " + skipped + ": folder not trusted yet\n");
  return true;
}

bool apply_team(Config& cfg, const TeamConfig& team, std::optional<bool> flag, Term& term) {
  bool on = false;
  std::string error;
  if (!team_enabled(flag, team, on, error) || (on && !check_team(team, cfg, error))) {
    term.styled(ansi::red, "error: " + visible(error) + "\n");
    return false;
  }
  cfg.team = on ? std::make_shared<const TeamConfig>(team) : nullptr;
  return true;
}

void print_team(Term& term, const TeamConfig& team, const Config& cfg, bool on) {
  term.out(std::string("team mode is ") + (on ? "on" : "off (turn it on with --team, PIKACHU_TEAM=on or \"enabled\": true)") + "\n");
  for (const std::string& line : team_lines(team, cfg)) term.out(line + "\n");
  if (team.files.empty()) term.styled(ansi::dim, "no team.json: add roles in ~/.pikachu/team.json or ./.pikachu/team.json\n");
}

bool team_command(const std::string& input, Agent& agent, Term& term) {
  if (input != "/team" && input != "/team on" && input != "/team off") return false;
  Config& cfg = agent.config();
  if (input == "/team") {
    if (cfg.team) print_team(term, *cfg.team, cfg, true);
    else term.out("team mode is off; /team on turns it on\n");
    return true;
  }
  const bool on = input == "/team on";
  if (on) {
    TeamConfig team;
    if (!load_team_files(cfg.cwd, term, can_ask_user(), team) || !apply_team(cfg, team, true, term)) return true;
  } else {
    cfg.team = nullptr;
  }
  term.out(std::string("team mode ") + (on ? "on" : "off") +
           (agent.started() ? ": it applies from the next conversation (/clear starts one)\n" : "\n"));
  return true;
}

}  // namespace ax
