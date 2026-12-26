#include "roles.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "acp.hpp"
#include "file_io.hpp"
#include "agent.hpp"
#include "provider.hpp"
#include "rpc.hpp"
#include "team_file.hpp"
#include "tools.hpp"

namespace ax {
namespace {

namespace fs = std::filesystem;
using json::Value;

constexpr size_t kMaxInstructions = 20000;

bool fail(std::string& error, std::string message) {
  error = std::move(message);
  return false;
}

bool valid_name(const std::string& name) {
  const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
  if (name.empty() || name.size() > 32 || !lower(name[0])) return false;
  return std::all_of(name.begin(), name.end(), [&](char c) { return lower(c) || (c >= '0' && c <= '9') || c == '-'; });
}

// A JSON number that is a whole one from 1 to `most`.
bool whole_number(const Value& v, int most) {
  const double n = v.as_num();
  return v.is_number() && !(n < 1 || n > most || std::floor(n) != n);
}

bool is_boolean(const Value& v, bool& out) {
  if (!v.is_bool()) return false;
  out = v.as_bool();
  return true;
}

bool has_nul(const std::string& s) { return s.find('\0') != std::string::npos; }

std::string joined(const std::vector<std::string>& items, const char* between) {
  std::string out;
  for (const std::string& item : items) out += (out.empty() ? "" : between) + item;
  return out;
}

// Reads one entry of "roles" into a Role, a group of fields at a time. The first problem found is the error.
class RoleReader {
 public:
  RoleReader(const Value& v, const std::string& where, const std::string& dir, Role& role, std::string& error)
      : v_(v), where_(where), dir_(dir), role_(role), error_(error), orchestrator_(role.name == "orchestrator") {}

  bool read() {
    return known_fields() && names() && agent() && description() && tools() && instructions() && max_turns();
  }

 private:
  bool bad(const std::string& what) { return fail(error_, where_ + what); }

  bool known_fields() {
    if (!v_.is_object()) return bad(" must be an object");
    static const std::set<std::string> all = {"description", "provider", "model", "effort", "tools", "agent", "edits",
                                              "instructions", "instructionsFile", "maxTurns"};
    static const std::set<std::string> orchestrators = {"provider", "model", "effort"};
    const auto& allowed = orchestrator_ ? orchestrators : all;
    for (const auto& [key, _] : v_.members()) {
      if (allowed.count(key)) continue;
      const bool limited = orchestrator_ && all.count(key);
      return bad((limited ? ": the orchestrator role only takes provider, model and effort, not " : ": unknown field ") + key);
    }
    return true;
  }

  // A field that, if present, holds one line.
  bool line(const char* key, std::string& out) {
    const Value* f = v_.find(key);
    if (!f) return true;
    const std::string& text = f->as_str();
    if (!f->is_string() || text.empty() || text.find_first_of("\r\n") != std::string::npos || has_nul(text))
      return bad(std::string(".") + key + " must be a nonempty single-line string");
    out = text;
    return true;
  }

  bool names() {
    return line("description", role_.description) && line("provider", role_.provider) && line("model", role_.model) &&
           line("effort", role_.effort) && line("agent", role_.agent);
  }

  // Another agent brings its own provider, tools and turns; only it takes "edits".
  bool agent() {
    const bool other = !role_.agent.empty();
    if (other) {
      for (const std::string key : {"provider", "tools", "maxTurns"}) {
        if (!v_.find(key)) continue;
        return bad(": " + key + " can't be used with agent, which brings its own" +
                   (key == "tools" ? "; use \"edits\" to say whether it may change files" : ""));
      }
      role_.tools.clear();
      role_.edits = role_.name == "worker";
    }
    const Value* edits = v_.find("edits");
    if (!edits) return true;
    if (!other) return bad(".edits is for roles with an agent; give this one write tools in tools");
    return is_boolean(*edits, role_.edits) || bad(".edits must be true or false");
  }

  bool description() {
    if (role_.description.empty() && !orchestrator_ && role_.name != "worker")
      return bad(": a role you add needs a description, so the orchestrator knows when to use it");
    return true;
  }

  bool tools() {
    const Value* list = v_.find("tools");
    if (!list) return true;
    if (!list->is_array()) return bad(".tools must be an array");
    role_.tools.clear();
    for (const Value& item : list->items()) {
      if (!item.is_string() || !child_tools().count(item.as_str())) {
        const std::string entry = item.is_string() ? "\"" + visible(item.as_str()) + "\"" : std::string("an entry");
        return bad(".tools: " + entry + " isn't one of search, read_file, write_file, edit_file, bash");
      }
      if (std::find(role_.tools.begin(), role_.tools.end(), item.as_str()) != role_.tools.end())
        return bad(".tools lists " + item.as_str() + " twice");
      role_.tools.push_back(item.as_str());
    }
    return true;
  }

  bool instructions() {
    const Value* text = v_.find("instructions");
    const Value* file = v_.find("instructionsFile");
    if (text && file) return bad(": use instructions or instructionsFile, not both");
    if (text) {
      if (!text->is_string() || has_nul(text->as_str())) return bad(".instructions must be a string");
      role_.instructions = text->as_str();
    }
    if (file && !instructions_file()) return false;
    if (role_.instructions.size() > kMaxInstructions)
      return bad(": instructions are longer than " + std::to_string(kMaxInstructions) + " bytes");
    return true;
  }

  // A file inside the team.json's folder, once links are followed.
  bool instructions_file() {
    std::string rel;
    if (!line("instructionsFile", rel)) return false;
    std::error_code ec;
    const std::string base = fs::weakly_canonical(dir_, ec).string();
    const std::string target = fs::weakly_canonical(fs::path(dir_) / rel, ec).string();
    const bool inside = target.size() > base.size() && target.starts_with(base) && target[base.size()] == '/';
    if (ec || fs::path(rel).is_absolute() || !inside) return bad(".instructionsFile must be a path inside " + base);
    return try_read_text(target, role_.instructions) || bad(".instructionsFile: can't read " + target);
  }

  bool max_turns() {
    const Value* m = v_.find("maxTurns");
    if (!m) return true;
    if (!whole_number(*m, 1000)) return bad(".maxTurns must be a whole number from 1 to 1000");
    role_.max_turns = static_cast<int>(m->as_num());
    return true;
  }

  const Value& v_;
  const std::string& where_;
  const std::string& dir_;
  Role& role_;
  std::string& error_;
  const bool orchestrator_;
};

// "enabled" and "maxParallel".
bool read_settings(TeamConfig& team, const Value& file, const std::string& path, std::string& error) {
  if (const Value* e = file.find("enabled")) {
    bool enabled = false;
    if (!is_boolean(*e, enabled)) return fail(error, path + ": enabled must be true or false");
    team.enabled = enabled;
  }
  if (const Value* m = file.find("maxParallel")) {
    if (!whole_number(*m, kMaxParallel))
      return fail(error, path + ": maxParallel must be a whole number from 1 to " + std::to_string(kMaxParallel));
    team.max_parallel = static_cast<int>(m->as_num());
  }
  return true;
}

// The role an entry describes. It replaces a same-named one as a whole; the built-in worker's tools are its default.
bool read_entry(const std::string& name, const Value& value, const std::string& path, const std::string& dir, Role& role,
                std::string& error) {
  const std::string where = path + ": roles." + name;
  role.name = name;
  if (name == "worker") role.tools = builtin_team().roles[1].tools;
  else if (name != "orchestrator") role.tools = {"read_file"};
  if (!RoleReader(value, where, dir, role, error).read()) return false;
  if (role.description.empty() && name == "worker") role.description = builtin_team().roles[1].description;
  if (name == "orchestrator") role.description = builtin_team().roles[0].description;
  role.source = path;
  return true;
}

void put_role(std::vector<Role>& roles, Role role) {
  const auto same = std::find_if(roles.begin(), roles.end(), [&](const Role& r) { return r.name == role.name; });
  if (same != roles.end()) *same = std::move(role);
  else roles.push_back(std::move(role));
}

bool read_roles(TeamConfig& team, const Value& roles, const std::string& path, const std::string& dir, std::string& error) {
  if (!roles.is_object()) return fail(error, path + ": roles must be an object");
  std::set<std::string> seen;
  for (const auto& [name, value] : roles.members()) {
    if (!seen.insert(name).second) return fail(error, path + ": roles." + name + " is there twice");
    if (!valid_name(name))
      return fail(error, path + ": role name \"" + visible(name) + "\" must be 1-32 characters: a-z first, then a-z, 0-9 or -");
    Role role;
    if (!read_entry(name, value, path, dir, role, error)) return false;
    put_role(team.roles, std::move(role));
  }
  // The built-in two stay first.
  std::stable_sort(team.roles.begin() + 2, team.roles.end(), [](const Role& a, const Role& b) { return a.name < b.name; });
  return true;
}

// Reads a team.json that exists into `team`.
bool load_team_file(TeamConfig& team, const std::string& path, std::string& error) {
  std::string text, parse_error;
  Value file;
  if (!try_read_text(path, text)) return fail(error, "can't read " + path);
  if (!json::try_parse(text, file, &parse_error)) return fail(error, path + ": " + parse_error);
  if (!merge_team_file(team, file, path, fs::path(path).parent_path().string(), error)) return false;
  team.files.push_back(path);
  return true;
}

std::string model_line(const Config& c) { return c.provider + "/" + c.model + " (" + c.effort + ")"; }

// Where a role's tasks would run now, or why they can't.
std::string where_now(const Role& role, const Config& base) {
  if (role.name == "orchestrator") return model_line(base);
  std::string problem;
  if (!role.agent.empty()) {
    AcpAgentSpec agent;
    if (!child_agent(role.agent, agent, problem)) return "not ready: " + problem;
    return role_runs_on(role) + (role.edits ? "" : "  read-only");
  }
  Config c;
  if (!child_config(base, role, "", "", "", c, problem)) return "not ready: " + problem;
  return model_line(c);
}

// The provider and model a child runs with, when the task or the role names either.
bool use_model(const Config& base, const std::string& provider, const std::string& model, Config& out, std::string& error) {
  const std::string id = provider.empty() ? base.provider : provider;
  std::string chosen = model;
  // Not $SERANE_MODEL: that is the main session's choice, which may be another provider's model.
  if (chosen.empty()) {
    const Provider* found = find_provider(id);
    if (!found) return fail(error, "unknown provider " + id);
    chosen = id == base.provider || found->id == base.provider ? base.model : found->models[0].id;
  }
  if (!set_provider(out, id, chosen, error)) return false;
  if (out.model != base.model || out.provider != base.provider) out.context_window = 0;
  return true;
}

}  // namespace

const std::set<std::string>& child_tools() {
  static const std::set<std::string> kTools = {"search", "read_file", "write_file", "edit_file", "apply_patch", "bash", "exec",
                                             "web_search", "web_fetch"};
  return kTools;
}

bool writes(const Role& role) {
  if (!role.agent.empty()) return role.edits;
  return std::any_of(role.tools.begin(), role.tools.end(), [](const std::string& t) { return is_file_write_tool(t); });
}

const Role* TeamConfig::find(const std::string& name) const {
  for (const Role& r : roles)
    if (r.name == name) return &r;
  return nullptr;
}

TeamConfig builtin_team() {
  TeamConfig team;
  team.roles = {
      {.name = "orchestrator",
       .description = "The main session: plans, delegates, reviews the results, runs builds and tests, reports to you.",
       .source = "built-in"},
      {.name = "worker",
       .description = "Implements one scoped task, writing only the files it is given.",
       .tools = {"read_file", "write_file", "edit_file", "apply_patch", "bash", "exec"},
       .source = "built-in"},
  };
  return team;
}

bool merge_team_file(TeamConfig& team, const json::Value& file, const std::string& path, const std::string& dir,
                     std::string& error) {
  if (!file.is_object()) return fail(error, path + " must hold a JSON object");
  for (const auto& [key, _] : file.members())
    if (key != "enabled" && key != "maxParallel" && key != "roles") return fail(error, path + ": unknown field " + key);
  if (!read_settings(team, file, path, error)) return false;
  const Value* roles = file.find("roles");
  return !roles || read_roles(team, *roles, path, dir, error);
}

std::string project_team_file(const std::string& cwd) { return cwd + "/.serane/team.json"; }

bool load_team(const std::string& cwd, bool project_ok, TeamConfig& team, std::string& skipped, std::string& error) {
  team = builtin_team();
  std::error_code ec;
  const std::string user = user_team_file();
  const std::string project = project_team_file(cwd);
  const bool same = fs::equivalent(user, project, ec);  // run from the home folder
  if (fs::exists(user, ec) && !load_team_file(team, user, error)) return false;
  if (same || !fs::exists(project, ec)) return true;
  if (project_ok) return load_team_file(team, project, error);
  skipped = project;
  return true;
}

bool team_enabled(std::optional<bool> flag, const TeamConfig& team, bool& on, std::string& error) {
  const char* e = std::getenv("SERANE_TEAM");
  const std::string v = !flag && e ? e : "";
  if (!v.empty() && v != "on" && v != "off") return fail(error, "SERANE_TEAM must be on or off");
  on = v.empty() ? flag.value_or(team.enabled.value_or(false)) : v == "on";
  return true;
}

void orchestrator_choice(const TeamConfig& team, std::string& provider, std::string& model, std::string& effort,
                         bool effort_set) {
  const Role* o = team.find("orchestrator");
  if (!o) return;
  if (provider.empty() && model.empty()) {
    provider = o->provider;
    model = o->model;
  }
  if (!effort_set && !o->effort.empty()) effort = o->effort;
}

bool child_config(const Config& base, const Role& role, const std::string& provider, const std::string& model,
                  const std::string& effort, Config& out, std::string& error) {
  out = base;
  // A task's provider replaces the role's provider and model; a task's model alone keeps the role's provider.
  const std::string p = !provider.empty() ? provider : role.provider;
  const std::string m = !model.empty() ? model : !provider.empty() ? "" : role.model;
  if ((!p.empty() || !m.empty()) && !use_model(base, p, m, out, error)) return false;
  if (const std::string& chosen = effort.empty() ? role.effort : effort; !chosen.empty()) out.effort = chosen;
  out.max_turns = role.max_turns > 0 ? role.max_turns : kDefaultChildTurns;
  out.role = role.name;
  out.team = nullptr;
  out.save = out.wakes = out.leave_running = out.watch = out.feedback = out.undo = out.cache_warming = false;
  return true;
}

bool child_agent(const std::string& id, AcpAgentSpec& out, std::string& error) {
  const std::vector<AcpAgentSpec> agents = acp_agents();
  const AcpAgentSpec* found = find_acp_agent(agents, id);
  if (!found) {
    std::vector<std::string> ids;
    for (const AcpAgentSpec& a : agents) ids.push_back(a.id);
    return fail(error, "unknown agent " + visible(id) + " (choose from " + joined(ids, ", ") + ")");
  }
  if (!acp_agent_installed(*found)) return fail(error, found->label + " isn't installed: " + found->install_hint);
  out = *found;
  return true;
}

std::vector<std::string> ready_agents() {
  std::vector<std::string> out;
  for (const AcpAgentSpec& a : acp_agents())
    if (acp_agent_installed(a)) out.push_back(a.id);
  return out;
}

std::string role_runs_on(const Role& role) {
  std::string where;
  if (!role.agent.empty()) {
    const std::vector<AcpAgentSpec> agents = acp_agents();
    const AcpAgentSpec* agent = find_acp_agent(agents, role.agent);
    where = agent ? agent->label : role.agent;
    if (!role.model.empty()) where += ", model " + role.model;
  } else if (!role.provider.empty()) {
    where = role.provider + (role.model.empty() ? "" : "/" + role.model);
  } else {
    where = role.model.empty() ? "your model" : role.model;
  }
  return where + (role.effort.empty() ? "" : " (" + role.effort + ")");
}

bool check_team(const TeamConfig& team, const Config& base, std::string& error) {
  for (const Role& r : team.roles)
    if (!role_ready(r, base, error)) return fail(error, "role " + r.name + " (" + r.source + "): " + error);
  return true;
}

bool role_ready(const Role& role, const Config& base, std::string& error) {
  Config c;
  AcpAgentSpec agent;
  if (role.name == "orchestrator") return true;
  return role.agent.empty() ? child_config(base, role, "", "", "", c, error) : child_agent(role.agent, agent, error);
}

std::vector<std::string> drop_unready(TeamConfig& team, const Config& base) {
  std::vector<std::string> out;
  for (size_t i = team.roles.size(); i-- > 0;) {
    std::string error;
    Role& role = team.roles[i];
    if (role_ready(role, base, error)) continue;
    out.push_back(role.name + " can't work now: " + error);
    if (role.name == "worker") role = builtin_team().roles[1];
    else team.roles.erase(team.roles.begin() + static_cast<long>(i));
  }
  return out;
}

std::vector<std::string> team_lines(const TeamConfig& team, const Config& base) {
  std::vector<std::string> out;
  for (const Role& r : team.roles) {
    const std::string tools = r.tools.empty() ? "" : "  tools " + joined(r.tools, ",");
    out.push_back(r.name + "  " + visible(where_now(r, base)) + tools + "  [" + visible(r.source) + "]\n    " +
                  visible(r.description));
  }
  return out;
}

}  // namespace ax
