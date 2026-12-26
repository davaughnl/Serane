#include "team_cli.hpp"

#include <filesystem>
#include <memory>

#include "agent.hpp"
#include "mcp.hpp"
#include "provider.hpp"
#include "repl.hpp"
#include "term_ui.hpp"

namespace ax {

namespace {
bool fail(Term& term, const std::string& error) {
  term.styled(ansi::red, "error: " + visible(error) + "\n");
  return false;
}

std::string joined_or(const std::vector<std::string>& ids, const char* none) {
  std::string out;
  for (const std::string& id : ids) out += (out.empty() ? "" : ", ") + id;
  return out.empty() ? none : out;
}

bool ask_trust(const std::string& project, Term& term) {
  term.styled(ansi::yellow, project + " sets up team mode: which providers and models run tasks, and their tools\n");
  discard_pending_input();
  term.styled(ansi::dim, "  Trust this folder? [y/N] ");
  std::string answer;
  const ReadResult read = read_line(answer);
  term.mark_line_start();
  return read == ReadResult::Line && (answer == "y" || answer == "Y" || answer == "yes");
}

// Whether the folder's own team.json counts. Asks, if it has one, isn't trusted yet and `may_ask`.
bool settle_trust(const std::string& cwd, Term& term, bool may_ask) {
  if (project_trusted(cwd)) return true;
  std::error_code ec;
  const std::string project = project_team_file(cwd);
  if (!may_ask || !std::filesystem::exists(project, ec) || !ask_trust(project, term)) return false;
  trust_project(cwd);
  return true;
}

// Plain /team: the editor where there are dialogs, else the roles.
void show_team(Repl& repl) {
  const Config& cfg = repl.agent().config();
  if (repl.dialog) edit_team(repl);
  else if (cfg.team) print_team(repl.term(), *cfg.team, cfg, true);
  else repl.term().out("team mode is off; /team on turns it on\n");
}

// /team on and /team off. A failure to turn it on has already been explained.
void switch_team(Repl& repl, bool on) {
  Agent& agent = repl.agent();
  Term& term = repl.term();
  Config& cfg = agent.config();
  if (on) {
    TeamConfig team;
    if (!load_team_files(cfg.cwd, term, can_ask_user(), team) ||
        !apply_team(cfg, std::move(team), true, term, repl.dialog != nullptr))
      return;
  } else {
    cfg.team = nullptr;
  }
  term.out(std::string("team mode ") + (on ? "on" : "off") +
           (agent.started() ? ": it applies from the next conversation (/clear starts one)\n" : "\n"));
}
}  // namespace

bool load_team_files(const std::string& cwd, Term& term, bool may_ask, TeamConfig& team) {
  const bool trusted = settle_trust(cwd, term, may_ask);
  std::string skipped, error;
  if (!load_team(cwd, trusted, team, skipped, error)) return fail(term, error);
  if (!skipped.empty()) term.styled(ansi::yellow, "skipping " + skipped + ": folder not trusted yet\n");
  return true;
}

bool apply_team(Config& cfg, TeamConfig team, std::optional<bool> flag, Term& term, bool lenient) {
  bool on = false;
  std::string error;
  if (!team_enabled(flag, team, on, error)) return fail(term, error);
  if (on && lenient)
    for (const std::string& why : drop_unready(team, cfg)) term.styled(ansi::yellow, visible(why) + " (/team changes it)\n");
  if (on && !check_team(team, cfg, error)) return fail(term, error);
  cfg.team = on ? std::make_shared<const TeamConfig>(std::move(team)) : nullptr;
  return true;
}

void print_team(Term& term, const TeamConfig& team, const Config& cfg, bool on) {
  term.out(std::string("team mode is ") + (on ? "on" : "off (turn it on with --team, SERANE_TEAM=on or \"enabled\": true)") + "\n");
  for (const std::string& line : team_lines(team, cfg)) term.out(line + "\n");
  std::vector<std::string> providers;
  for (const Provider* p : ready_providers()) providers.push_back(p->id);
  term.styled(ansi::dim, "roles can use, as \"provider\": " + joined_or(providers, "none signed in") +
                             "\n              as \"agent\": " + joined_or(ready_agents(), "none installed") + "\n");
  if (team.files.empty()) term.styled(ansi::dim, "no team.json: add roles in ~/.serane/team.json or ./.serane/team.json\n");
}

bool team_command(const std::string& input, Repl& repl) {
  if (input == "/team") show_team(repl);
  else if (input == "/team on") switch_team(repl, true);
  else if (input == "/team off") switch_team(repl, false);
  else return false;
  return true;
}

}  // namespace ax
