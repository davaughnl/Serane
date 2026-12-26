// The interactive /team editor: the roster, what each member runs on, and adding or changing members.
#include <algorithm>
#include <memory>
#include <optional>
#include <string_view>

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

// What follows prefix in an item's command, if it starts with it.
std::optional<std::string> after(const std::string& command, std::string_view prefix) {
  if (!command.starts_with(prefix)) return std::nullopt;
  return command.substr(prefix.size());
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
    while (const std::optional<std::string> picked = ui_.pick(overview(selected))) {
      selected = act(*picked);
      if (!load()) return;
    }
    if (changed_ && repl_.agent().started())
      term().out("the team changes from your next conversation (/clear starts one)\n");
  }

 private:
  // What can be changed about one member, by the command its item gives.
  struct Editor {
    const char* command;
    void (TeamDialog::*edit)(const Role&);
  };

  Term& term() { return repl_.term(); }
  Config& cfg() { return repl_.agent().config(); }

  // ---- the files ----

  // Reads the files again, and gives the session the team they describe.
  bool load() {
    std::string skipped, error;
    if (!load_team(cfg().cwd, project_trusted(cfg().cwd, "team"), team_, skipped, error)) {
      term().styled(ansi::red, "error: " + visible(error) + "\n");
      return false;
    }
    cfg().team = nullptr;  // none while the new one is checked, or at all when it's off
    if (on_) cfg().team = ready_team();
    return true;
  }

  std::shared_ptr<const TeamConfig> ready_team() {
    TeamConfig ready = team_;
    drop_unready(ready, cfg());
    return std::make_shared<const TeamConfig>(std::move(ready));
  }

  // Says how a write went: `what` if it worked, when there is something to say.
  bool saved(bool ok, const std::string& error, const std::string& what) {
    if (!ok) {
      term().styled(ansi::red, "not saved: " + visible(error) + "\n");
      return false;
    }
    if (!what.empty()) term().out(what + "\n");
    changed_ = true;
    return true;
  }

  bool save(const Role& role, const Fields& fields, const std::string& what = "") {
    std::string error;
    const bool ok = set_role(role_file(role), role.name, fields, error);
    return saved(ok, error, what) && load();
  }

  void turn(bool on) {
    std::string error;
    const bool ok = set_team_enabled(user_team_file(), on, error);
    if (saved(ok, error, std::string("team mode is ") + (on ? "on" : "off"))) on_ = on;
  }

  // ---- the overview ----

  // Does what was picked, and returns the item to select next.
  std::string act(const std::string& picked) {
    if (picked == "switch") turn(!on_);
    else if (picked == "lead") change_lead();
    else if (picked == "add") return add();
    else if (const auto name = after(picked, "role:"); name && team_.find(*name)) change(*name);
    return picked;
  }

  std::string lead() { return cfg().model.empty() ? "no model yet" : cfg().model; }

  std::string where(const Role& role) {
    std::string problem;
    if (!role_ready(role, cfg(), problem)) return "not ready: " + problem;
    const std::string runs_on = follows_lead(role) ? "same as the lead" : role_runs_on(role);
    return runs_on + (writes(role) ? " · can edit files" : " · read-only");
  }

  Choices overview(const std::string& selected) {
    Choices c{"Your team"};
    c.subtitle = on_ ? "The lead splits up your request, teammates work at the same time, and the lead checks the result."
                     : "Teammates that work at the same time, each on the model or agent you choose. It's off now.";
    const auto item = [&](std::string label, std::string detail, std::string command) {
      add_item(c, selected, std::move(label), std::move(detail), std::move(command));
    };
    item("Team mode", on_ ? "on" : "off", "switch");
    item("lead", lead() + " · the model you talk to", "lead");
    for (const Role& r : team_.roles)
      if (r.name != "orchestrator") item(r.name, where(r), "role:" + r.name);
    item("+ Add a teammate", "", "add");
    return c;
  }

  void change_lead() {
    const auto current = [this] { return cfg().provider + "/" + cfg().model; };
    const std::string before = current();
    repl_.choose_model();
    const Role* role = team_.find("orchestrator");
    if (before == current() || !role || role->source == "built-in") return;
    save(*role, {{"provider", cfg().provider}, {"model", cfg().model}});  // or the file's would win next time
  }

  // ---- what a member runs on ----

  // The agents and models there are to choose from, with `now`'s marked.
  Choices where_choices(const std::string& name, const Role* now, const ModelList& models) {
    Choices c{"What does " + name + " run on?"};
    c.subtitle = "An agent you have installed, with its own sign-in, or a model of a connected provider.";
    c.search = true;
    const auto item = [&](bool current, Choice choice) {
      if (current) c.selected = c.items.size(), c.current = static_cast<long>(c.items.size());
      c.items.push_back(std::move(choice));
    };
    item(now && follows_lead(*now), {"Same as the lead", lead(), "lead"});
    for (const AcpAgentSpec& a : acp_agents())
      if (acp_agent_installed(a)) item(now && now->agent == a.id, {a.label, "agent, with its own sign-in", "agent:" + a.id});
    for (size_t i = 0; i < models.models.size(); ++i) {
      const ListedModel& m = models.models[i];
      const Provider* p = find_provider(m.provider);
      const bool current = now && now->agent.empty() && now->provider == m.provider && now->model == m.id;
      item(current, {m.id, p ? p->label : m.provider, "model:" + std::to_string(i)});
    }
    c.items.push_back({"+ Connect a provider", "", "connect", 0, true});
    return c;
  }

  // Asks what does the role's tasks: another agent, or a model of any connected provider.
  std::optional<RunsOn> choose_where(const std::string& name, const Role* now) {
    for (;;) {
      const ModelList* models = repl_.models();
      if (!models) return {};
      const std::optional<std::string> picked = ui_.pick(where_choices(name, now, *models));
      if (!picked) return {};
      if (*picked == "connect") {
        repl_.connect();
        continue;
      }
      if (const auto agent = after(*picked, "agent:")) return RunsOn{*agent, "", ""};
      const auto index = after(*picked, "model:");
      if (!index) return RunsOn{};  // the same as the lead
      const ListedModel& m = models->models[std::stoul(*index)];
      return RunsOn{"", m.provider, m.id};
    }
  }

  // ---- adding a member ----

  // What is asked before what a new member runs on.
  struct Draft {
    Role role;
    Fields fields;
    bool edits = false;
  };

  Draft from_template(const std::string& picked) {
    Draft draft;
    for (const Template& t : templates())
      if (t.name == picked) {
        draft.role.name = role_name(t.name, team_);
        draft.edits = t.edits;
        draft.fields = {{"description", t.about}, {"instructions", t.instructions}};
      }
    return draft;
  }

  std::optional<Draft> from_questions() {
    const std::optional<std::string> name = ui_.ask({"What is it called?", "", "such as security", "", false, false});
    if (!name) return {};
    Draft draft;
    draft.role.name = role_name(*name, team_);
    if (draft.role.name.empty()) {
      term().styled(ansi::yellow, "a name needs some letters from a to z\n");
      return {};
    }
    const std::optional<std::string> about = ui_.ask(
        {"What is " + draft.role.name + " for?", kAboutHint, "such as: checks changes for security problems", "", false, false});
    if (!about) return {};
    Choices may{"May " + draft.role.name + " change files?"};
    may.items = {{"No, only read", "reviews, research", "no"}, {"Yes, the ones the lead gives it", "", "yes"}};
    const std::optional<std::string> answer = ui_.pick(std::move(may));
    if (!answer) return {};
    draft.edits = *answer == "yes";
    draft.fields.emplace_back("description", *about);
    return draft;
  }

  std::optional<Draft> choose_member() {
    Choices c{"Add a teammate"};
    c.subtitle = "The lead decides who gets which task from what they are for.";
    for (const Template& t : templates()) c.items.push_back({t.name, t.about, t.name});
    c.items.push_back({"Something else", "name it, and say what it's for", "custom"});
    const std::optional<std::string> picked = ui_.pick(std::move(c));
    if (!picked) return {};
    std::optional<Draft> draft = *picked == "custom" ? from_questions() : from_template(*picked);
    if (draft) draft->role.source = user_team_file();
    return draft;
  }

  // Saves a new member. Returns the item to select in the overview.
  std::string add() {
    std::optional<Draft> draft = choose_member();
    if (!draft) return "add";
    Role& role = draft->role;
    const std::optional<RunsOn> on = choose_where(role.name, nullptr);
    if (!on) return "add";
    role.edits = draft->edits;  // so that moving it to an agent, or not, keeps that
    const bool own_agent = !on->agent.empty();
    if (own_agent) role.agent = on->agent;
    const auto append = [&](Fields part) {
      for (auto& field : part) draft->fields.push_back(std::move(field));
    };
    append(runs_on_fields(role, *on));
    if (!own_agent) append(edits_fields(role, draft->edits));
    if (!save(role, draft->fields)) return "add";
    const bool leads = !own_agent && on->model.empty();
    term().out("added " + role.name + ", on " + (leads ? "the lead's model" : role_runs_on(*team_.find(role.name))) + "\n");
    if (!on_) turn(true);
    return "role:" + role.name;
  }

  // ---- changing a member ----

  Choices member(const Role& role, const std::string& selected) {
    Choices c{role.name};
    c.subtitle = role.description;
    const auto item = [&](const char* label, std::string detail, const char* command) {
      add_item(c, selected, label, std::move(detail), command);
    };
    const bool worker = role.name == "worker";
    const std::string agents_own = "the agent's own choice";
    const std::string own_effort = role.agent.empty() ? "same as the lead" : agents_own;
    item("Runs on", follows_lead(role) ? "same as the lead" : role_runs_on(role), "where");
    if (!role.agent.empty()) item("Model", role.model.empty() ? agents_own : role.model, "model");
    item("Reasoning effort", role.effort.empty() ? own_effort : role.effort, "effort");
    if (!worker) item("Can edit files", writes(role) ? "yes, the ones the lead gives it" : "no, only read", "edits");
    item("What it's for", role.description, "about");
    const std::string first_line = role.instructions.substr(0, role.instructions.find('\n'));
    item("Instructions", role.instructions.empty() ? "none" : first_line, "instructions");
    if (role.source != "built-in") item(worker ? "Put back the defaults" : "Remove from the team", "", "remove");
    return c;
  }

  void edit_where(const Role& role) {
    if (const auto on = choose_where(role.name, &role)) save(role, runs_on_fields(role, *on));
  }

  void edit_model(const Role& role) {
    const auto model = ui_.ask({"Which model should " + role.name + " use?",
                                "The agent's name for it. Leave it empty for its own choice.", "such as opus", role.model,
                                false, true});
    if (model) save(role, {{"model", or_null(*model)}});
  }

  void edit_effort(const Role& role) {
    Choices c{"Reasoning effort for " + role.name};
    c.items.push_back({role.agent.empty() ? "Same as the lead" : "The agent's own choice", "", "none"});
    for (const char* level : {"low", "medium", "high", "xhigh", "max"}) {
      if (role.effort == level) c.selected = c.items.size();
      c.items.push_back({level, "", level});
    }
    if (const auto level = ui_.pick(std::move(c))) save(role, {{"effort", or_null(*level == "none" ? "" : *level)}});
  }

  void toggle_edits(const Role& role) { save(role, edits_fields(role, !writes(role))); }

  void edit_about(const Role& role) {
    const auto about = ui_.ask({"What is " + role.name + " for?", kAboutHint, "", role.description, false, false});
    if (about) save(role, {{"description", *about}});
  }

  void edit_instructions(const Role& role) {
    const auto text = ui_.ask({"Instructions for " + role.name, "Added to every task it gets. Leave it empty for none.", "",
                               role.instructions, false, true});
    if (text) save(role, {{"instructionsFile", json::Value()}, {"instructions", or_null(*text)}});
  }

  // True if the member's entry is gone.
  bool remove(const Role& role) {
    std::string error;
    const bool ok = remove_role(role_file(role), role.name, error);
    return saved(ok, error, (role.name == "worker" ? "reset " : "removed ") + role.name);
  }

  // By value: saving loads the team again, and a name in it would go with the old one.
  void change(const std::string name) {
    static constexpr Editor kEditors[] = {
        {"where", &TeamDialog::edit_where},   {"model", &TeamDialog::edit_model},
        {"effort", &TeamDialog::edit_effort}, {"edits", &TeamDialog::toggle_edits},
        {"about", &TeamDialog::edit_about},   {"instructions", &TeamDialog::edit_instructions},
    };
    std::string selected;
    while (const Role* found = team_.find(name)) {
      const Role role = *found;
      const std::optional<std::string> picked = ui_.pick(member(role, selected));
      if (!picked) return;
      selected = *picked;
      if (selected == "remove" && remove(role)) return;
      for (const Editor& e : kEditors)
        if (selected == e.command) (this->*e.edit)(role);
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
