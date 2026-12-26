// The interactive /team editor: the roster, what each member runs on, and adding or changing members.
#include <algorithm>
#include <memory>

#include "acp.hpp"
#include "mcp.hpp"
#include "provider.hpp"
#include "repl.hpp"
#include "team_cli.hpp"
#include "team_file.hpp"

namespace ax {

namespace {

// A ready-made teammate offered when adding one.
struct Template {
  const char *name, *about, *instructions;
  bool edits;
};

const std::vector<Template>& templates() {
  static const std::vector<Template> t = {
      {"reviewer", "Reviews a finished change for bugs, regressions and missing tests.",
       "Look for real problems: wrong behaviour, broken edge cases, missing tests. Give the file and line of each, and how it "
       "fails. Say so if there are none.", false},
      {"researcher", "Finds out how something in the code works, and reports back.",
       "Answer the question with the files and lines that prove it. Say what you couldn't find out.", false},
      {"tester", "Writes tests for a change, and fixes tests that broke.",
       "Test behaviour, including edge cases, in the style of the project's existing tests.", true},
      {"frontend", "Builds and polishes user interfaces.",
       "Match the project's existing components, spacing and colours. Cover empty, loading and error states.", true},
      {"writer", "Writes and updates documentation.", "Be short and exact, and check what you write against the code.", true},
  };
  return t;
}

// No model, provider or agent of its own.
bool follows_lead(const Role& role) { return role.agent.empty() && role.provider.empty() && role.model.empty(); }

// An emptied answer removes the field.
json::Value or_null(const std::string& s) { return s.empty() ? json::Value() : json::Value(s); }

void add_item(Choices& c, const std::string& selected, std::string label, std::string detail, std::string command) {
  if (command == selected) c.selected = c.items.size();
  c.items.push_back({std::move(label), std::move(detail), std::move(command)});
}

constexpr const char* kAboutHint = "The lead reads this to decide which tasks to give it.";

class TeamDialog {
 public:
  explicit TeamDialog(Repl& repl) : repl_(repl), ui_(*repl.dialog), on_(repl.agent().config().team != nullptr) {}

  void run() {
    if (!load()) return;
    std::string selected = team_.roles.size() <= 2 ? "add" : "";  // the first thing to do with a new team
    for (;;) {
      const std::optional<std::string> picked = ui_.pick(overview(selected));
      if (!picked) break;
      selected = *picked;
      if (selected == "switch") turn(!on_);
      else if (selected == "lead") change_lead();
      else if (selected == "add") selected = add();
      else if (const Role* role = team_.find(selected.substr(5))) change(role->name);  // role:<name>
      if (!load()) return;
    }
    if (changed_ && repl_.agent().started())
      term().out("the team changes from your next conversation (/clear starts one)\n");
  }

 private:
  Term& term() { return repl_.term(); }
  Config& cfg() { return repl_.agent().config(); }

  // Reads the files again, and gives the session the team they describe.
  bool load() {
    std::string skipped, error;
    if (!load_team(cfg().cwd, project_trusted(cfg().cwd), team_, skipped, error)) {
      term().styled(ansi::red, "error: " + visible(error) + "\n");
      return false;
    }
    cfg().team = nullptr;
    if (on_) {
      TeamConfig ready = team_;
      drop_unready(ready, cfg());
      cfg().team = std::make_shared<const TeamConfig>(std::move(ready));
    }
    return true;
  }

  bool saved(bool ok, const std::string& error, const std::string& what) {
    if (!ok) term().styled(ansi::red, "not saved: " + visible(error) + "\n");
    else if (!what.empty()) term().out(what + "\n");
    changed_ = changed_ || ok;
    return ok;
  }

  bool save(const Role& role, const Fields& fields, const std::string& what) {
    std::string error;
    return saved(set_role(role_file(role), role.name, fields, error), error, what) && load();
  }

  void turn(bool on) {
    std::string error;
    if (saved(set_team_enabled(user_team_file(), on, error), error, std::string("team mode is ") + (on ? "on" : "off"))) on_ = on;
  }

  std::string lead() { return cfg().model.empty() ? "no model yet" : cfg().model; }

  std::string where(const Role& role) {
    std::string problem;
    if (!role_ready(role, cfg(), problem)) return "not ready: " + problem;
    return (follows_lead(role) ? "same as the lead" : role_runs_on(role)) + (writes(role) ? " · can edit files" : " · read-only");
  }

  Choices overview(const std::string& selected) {
    Choices c{"Your team"};
    c.subtitle = on_ ? "The lead splits up your request, teammates work at the same time, and the lead checks the result."
                     : "Teammates that work at the same time, each on the model or agent you choose. It's off now.";
    add_item(c, selected, "Team mode", on_ ? "on" : "off", "switch");
    add_item(c, selected, "lead", lead() + " · the model you talk to", "lead");
    for (const Role& r : team_.roles)
      if (r.name != "orchestrator") add_item(c, selected, r.name, where(r), "role:" + r.name);
    add_item(c, selected, "+ Add a teammate", "", "add");
    return c;
  }

  void change_lead() {
    const std::string before = cfg().provider + "/" + cfg().model;
    repl_.choose_model();
    const Role* role = team_.find("orchestrator");
    if (before == cfg().provider + "/" + cfg().model || !role || role->source == "built-in") return;
    save(*role, {{"provider", cfg().provider}, {"model", cfg().model}}, "");  // or the file's would win next time
  }

  // Asks what does the role's tasks: another agent, or a model of any connected provider.
  std::optional<RunsOn> choose_where(const std::string& name, const Role* now) {
    for (;;) {
      const ModelList* models = repl_.models();
      if (!models) return {};
      Choices c{"What does " + name + " run on?"};
      c.subtitle = "An agent you have installed, with its own sign-in, or a model of a connected provider.";
      c.search = true;
      auto item = [&](bool current, Choice choice) {
        if (current && now) c.selected = c.items.size(), c.current = static_cast<long>(c.items.size());
        c.items.push_back(std::move(choice));
      };
      item(now && follows_lead(*now), {"Same as the lead", lead(), "lead"});
      for (const AcpAgentSpec& a : acp_agents())
        if (acp_agent_installed(a)) item(now && now->agent == a.id, {a.label, "agent, with its own sign-in", "agent:" + a.id});
      for (size_t i = 0; i < models->models.size(); ++i) {
        const ListedModel& m = models->models[i];
        const Provider* p = find_provider(m.provider);
        item(now && now->agent.empty() && now->provider == m.provider && now->model == m.id,
             {m.id, p ? p->label : m.provider, "model:" + std::to_string(i)});
      }
      c.items.push_back({"+ Connect a provider", "", "connect", 0, true});
      const std::optional<std::string> picked = ui_.pick(std::move(c));
      if (!picked) return {};
      if (*picked == "connect") {
        repl_.connect();
        continue;
      }
      if (picked->rfind("agent:", 0) == 0) return RunsOn{picked->substr(6), "", ""};
      if (picked->rfind("model:", 0) != 0) return RunsOn{};
      const ListedModel& m = models->models[static_cast<size_t>(std::stoul(picked->substr(6)))];
      return RunsOn{"", m.provider, m.id};
    }
  }

  // Returns the item to select in the overview.
  std::string add() {
    Choices c{"Add a teammate"};
    c.subtitle = "The lead decides who gets which task from what they are for.";
    for (const Template& t : templates()) c.items.push_back({t.name, t.about, t.name});
    c.items.push_back({"Something else", "name it, and say what it's for", "custom"});
    const std::optional<std::string> picked = ui_.pick(std::move(c));
    if (!picked) return "add";
    Role role;
    role.source = user_team_file();
    bool edits = false;
    Fields fields;
    if (*picked == "custom") {
      const std::optional<std::string> name = ui_.ask({"What is it called?", "", "such as security", "", false, false});
      if (!name) return "add";
      role.name = role_name(*name, team_);
      if (role.name.empty()) {
        term().styled(ansi::yellow, "a name needs some letters from a to z\n");
        return "add";
      }
      const std::optional<std::string> about =
          ui_.ask({"What is " + role.name + " for?", kAboutHint, "such as: checks changes for security problems", "", false, false});
      if (!about) return "add";
      Choices may{"May " + role.name + " change files?"};
      may.items = {{"No, only read", "reviews, research", "no"}, {"Yes, the ones the lead gives it", "", "yes"}};
      const std::optional<std::string> answer = ui_.pick(std::move(may));
      if (!answer) return "add";
      edits = *answer == "yes";
      fields.emplace_back("description", *about);
    } else {
      for (const Template& t : templates())
        if (t.name == *picked) {
          role.name = role_name(t.name, team_);
          edits = t.edits;
          fields = {{"description", t.about}, {"instructions", t.instructions}};
        }
    }
    const std::optional<RunsOn> on = choose_where(role.name, nullptr);
    if (!on) return "add";
    role.edits = edits;  // so that moving it to an agent, or not, keeps that
    if (!on->agent.empty()) role.agent = on->agent;
    for (Fields part : {runs_on_fields(role, *on), on->agent.empty() ? edits_fields(role, edits) : Fields{}})
      for (auto& f : part) fields.push_back(std::move(f));
    if (!save(role, fields, "")) return "add";
    term().out("added " + role.name + ", on " + (on->agent.empty() && on->model.empty() ? "the lead's model" : role_runs_on(*team_.find(role.name))) + "\n");
    if (!on_) turn(true);
    return "role:" + role.name;
  }

  // By value: saving loads the team again, and a name in it would go with the old one.
  void change(const std::string name) {
    std::string selected;
    while (const Role* found = team_.find(name)) {
      const Role role = *found;
      Choices c{role.name};
      c.subtitle = role.description;
      auto item = [&](const char* label, std::string detail, const char* command) {
        add_item(c, selected, label, std::move(detail), command);
      };
      const bool custom = role.source != "built-in", worker = role.name == "worker";
      item("Runs on", follows_lead(role) ? "same as the lead" : role_runs_on(role), "where");
      if (!role.agent.empty()) item("Model", role.model.empty() ? "the agent's own choice" : role.model, "model");
      item("Reasoning effort", !role.effort.empty() ? role.effort : role.agent.empty() ? "same as the lead" : "the agent's own choice", "effort");
      if (!worker) item("Can edit files", writes(role) ? "yes, the ones the lead gives it" : "no, only read", "edits");
      item("What it's for", role.description, "about");
      item("Instructions", role.instructions.empty() ? "none" : role.instructions.substr(0, role.instructions.find('\n')), "instructions");
      if (custom) item(worker ? "Put back the defaults" : "Remove from the team", "", "remove");
      const std::optional<std::string> picked = ui_.pick(std::move(c));
      if (!picked) return;
      selected = *picked;
      if (selected == "where") {
        if (const auto where = choose_where(role.name, &role)) save(role, runs_on_fields(role, *where), "");
      } else if (selected == "model") {
        const auto model = ui_.ask({"Which model should " + role.name + " use?", "The agent's name for it. Leave it empty for its own choice.",
                                    "such as opus", role.model, false, true});
        if (model) save(role, {{"model", or_null(*model)}}, "");
      } else if (selected == "effort") {
        Choices e{"Reasoning effort for " + role.name};
        e.items.push_back({role.agent.empty() ? "Same as the lead" : "The agent's own choice", "", "none"});
        for (const char* level : {"low", "medium", "high", "xhigh", "max"}) {
          if (role.effort == level) e.selected = e.items.size();
          e.items.push_back({level, "", level});
        }
        if (const auto level = ui_.pick(std::move(e))) save(role, {{"effort", or_null(*level == "none" ? "" : *level)}}, "");
      } else if (selected == "edits") {
        save(role, edits_fields(role, !writes(role)), "");
      } else if (selected == "about") {
        const auto about = ui_.ask({"What is " + role.name + " for?", kAboutHint, "", role.description, false, false});
        if (about) save(role, {{"description", *about}}, "");
      } else if (selected == "instructions") {
        const auto text = ui_.ask({"Instructions for " + role.name, "Added to every task it gets. Leave it empty for none.", "", role.instructions, false, true});
        if (text) save(role, {{"instructionsFile", json::Value()}, {"instructions", or_null(*text)}}, "");
      } else if (selected == "remove") {
        std::string error;
        if (saved(remove_role(role_file(role), role.name, error), error, (worker ? "reset " : "removed ") + role.name)) return;
      }
    }
  }

  Repl& repl_;
  Dialog& ui_;
  TeamConfig team_;
  bool on_, changed_ = false;
};

}  // namespace

void edit_team(Repl& repl) { TeamDialog(repl).run(); }

}  // namespace ax
