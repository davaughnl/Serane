#include "roles.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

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

bool valid_name(const std::string& name) {
  if (name.empty() || name.size() > 32 || name[0] < 'a' || name[0] > 'z') return false;
  return std::all_of(name.begin(), name.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

bool fail(std::string& error, std::string message) {
  error = std::move(message);
  return false;
}

bool line(const Value& v, const char* key, std::string& out, const std::string& where, std::string& error) {
  const Value* f = v.find(key);
  if (!f) return true;
  if (!f->is_string() || f->as_str().empty() || f->as_str().find_first_of("\r\n") != std::string::npos ||
      f->as_str().find('\0') != std::string::npos) {
    return fail(error, where + "." + key + " must be a nonempty single-line string");
  }
  out = f->as_str();
  return true;
}

bool read_role(const std::string& name, const Value& v, const std::string& where, const std::string& dir, Role& role,
               std::string& error) {
  const bool orchestrator = name == "orchestrator";
  if (!v.is_object()) return fail(error, where + " must be an object");
  static const std::set<std::string> kAll = {"description", "provider", "model", "effort", "tools", "agent", "edits",
                                             "instructions", "instructionsFile", "maxTurns"};
  static const std::set<std::string> kOrchestrator = {"provider", "model", "effort"};
  const auto& allowed = orchestrator ? kOrchestrator : kAll;
  for (const auto& [key, _] : v.members()) {
    if (!allowed.count(key)) {
      const bool limited = orchestrator && kAll.count(key);
      return fail(error, where + ": " + (limited ? "the orchestrator role only takes provider, model and effort, not " : "unknown field ") + key);
    }
  }
  if (!line(v, "description", role.description, where, error) || !line(v, "provider", role.provider, where, error) ||
      !line(v, "model", role.model, where, error) || !line(v, "effort", role.effort, where, error) ||
      !line(v, "agent", role.agent, where, error))
    return false;
  if (!role.agent.empty()) {
    for (const char* key : {"provider", "tools", "maxTurns"})
      if (v.find(key)) {
        return fail(error, where + ": " + key + " can't be used with agent, which brings its own" +
                               (std::string(key) == "tools" ? "; use \"edits\" to say whether it may change files" : ""));
      }
    role.tools.clear();
    role.edits = name == "worker";
  }
  if (const Value* e = v.find("edits")) {
    if (role.agent.empty()) return fail(error, where + ".edits is for roles with an agent; give this one write tools in tools");
    if (!e->is_bool()) return fail(error, where + ".edits must be true or false");
    role.edits = e->as_bool();
  }
  if (role.description.empty() && !orchestrator && name != "worker")
    return fail(error, where + ": a role you add needs a description, so the orchestrator knows when to use it");
  if (const Value* t = v.find("tools")) {
    if (!t->is_array()) return fail(error, where + ".tools must be an array");
    role.tools.clear();
    for (const Value& item : t->items()) {
      if (!item.is_string() || !child_tools().count(item.as_str())) {
        return fail(error, where + ".tools: " + (item.is_string() ? "\"" + visible(item.as_str()) + "\"" : std::string("an entry")) +
                               " isn't one of search, read_file, write_file, edit_file, bash");
      }
      if (std::find(role.tools.begin(), role.tools.end(), item.as_str()) != role.tools.end())
        return fail(error, where + ".tools lists " + item.as_str() + " twice");
      role.tools.push_back(item.as_str());
    }
  }
  const Value* inline_text = v.find("instructions");
  const Value* file = v.find("instructionsFile");
  if (inline_text && file) return fail(error, where + ": use instructions or instructionsFile, not both");
  if (inline_text) {
    if (!inline_text->is_string() || inline_text->as_str().find('\0') != std::string::npos)
      return fail(error, where + ".instructions must be a string");
    role.instructions = inline_text->as_str();
  }
  if (file) {
    std::string rel;
    if (!line(v, "instructionsFile", rel, where, error)) return false;
    std::error_code ec;
    const fs::path base = fs::weakly_canonical(dir, ec);
    const fs::path target = fs::weakly_canonical(fs::path(dir) / rel, ec);
    const std::string b = base.string(), t = target.string();
    if (ec || fs::path(rel).is_absolute() || t.size() <= b.size() || t.compare(0, b.size(), b) != 0 || t[b.size()] != '/')
      return fail(error, where + ".instructionsFile must be a path inside " + b);
    if (!try_read_text(t, role.instructions)) return fail(error, where + ".instructionsFile: can't read " + t);
  }
  if (role.instructions.size() > kMaxInstructions)
    return fail(error, where + ": instructions are longer than " + std::to_string(kMaxInstructions) + " bytes");
  if (const Value* m = v.find("maxTurns")) {
    const double n = m->as_num();
    if (!m->is_number() || n < 1 || n > 1000 || std::floor(n) != n)
      return fail(error, where + ".maxTurns must be a whole number from 1 to 1000");
    role.max_turns = static_cast<int>(n);
  }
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
  team.roles.resize(2);
  Role& orchestrator = team.roles[0];
  orchestrator.name = "orchestrator";
  orchestrator.description = "The main session: plans, delegates, reviews the results, runs builds and tests, reports to you.";
  Role& worker = team.roles[1];
  worker.name = "worker";
  worker.description = "Implements one scoped task, writing only the files it is given.";
  worker.tools = {"read_file", "write_file", "edit_file", "apply_patch", "bash", "exec"};
  orchestrator.source = worker.source = "built-in";
  return team;
}

bool merge_team_file(TeamConfig& team, const json::Value& file, const std::string& path, const std::string& dir,
                     std::string& error) {
  if (!file.is_object()) return fail(error, path + " must hold a JSON object");
  for (const auto& [key, _] : file.members())
    if (key != "enabled" && key != "maxParallel" && key != "roles") return fail(error, path + ": unknown field " + key);
  if (const Value* e = file.find("enabled")) {
    if (!e->is_bool()) return fail(error, path + ": enabled must be true or false");
    team.enabled = e->as_bool();
  }
  if (const Value* m = file.find("maxParallel")) {
    const double n = m->as_num();
    if (!m->is_number() || n < 1 || n > kMaxParallel || std::floor(n) != n)
      return fail(error, path + ": maxParallel must be a whole number from 1 to " + std::to_string(kMaxParallel));
    team.max_parallel = static_cast<int>(n);
  }
  const Value* roles = file.find("roles");
  if (!roles) return true;
  if (!roles->is_object()) return fail(error, path + ": roles must be an object");
  std::set<std::string> seen;
  for (const auto& [name, value] : roles->members()) {
    const std::string where = path + ": roles." + name;
    if (!seen.insert(name).second) return fail(error, where + " is there twice");
    if (!valid_name(name))
      return fail(error, path + ": role name \"" + visible(name) + "\" must be 1-32 characters: a-z first, then a-z, 0-9 or -");
    // A role replaces a same-named one as a whole; the built-in worker's tools are its default.
    Role role;
    role.name = name;
    if (name == "worker") role.tools = builtin_team().roles[1].tools;
    else if (name != "orchestrator") role.tools = {"read_file"};
    if (!read_role(name, value, where, dir, role, error)) return false;
    if (role.description.empty() && name == "worker") role.description = builtin_team().roles[1].description;
    if (name == "orchestrator") role.description = builtin_team().roles[0].description;
    role.source = path;
    auto it = std::find_if(team.roles.begin(), team.roles.end(), [&](const Role& r) { return r.name == name; });
    if (it != team.roles.end()) *it = std::move(role);
    else team.roles.push_back(std::move(role));
  }
  std::stable_sort(team.roles.begin() + 2, team.roles.end(), [](const Role& a, const Role& b) { return a.name < b.name; });
  return true;
}

std::string project_team_file(const std::string& cwd) { return cwd + "/.serane/team.json"; }

bool load_team(const std::string& cwd, bool project_ok, TeamConfig& team, std::string& skipped, std::string& error) {
  team = builtin_team();
  const std::string user = user_team_file();
  const std::string project = project_team_file(cwd);
  std::error_code ec;
  const bool same = fs::equivalent(user, project, ec);
  for (const auto& [path, is_project] : {std::pair{user, false}, std::pair{project, true}}) {
    if ((is_project && same) || !fs::exists(path, ec)) continue;
    if (is_project && !project_ok) {
      skipped = path;
      continue;
    }
    std::string text, parse_error;
    Value v;
    if (!try_read_text(path, text)) return fail(error, "can't read " + path);
    if (!json::try_parse(text, v, &parse_error)) return fail(error, path + ": " + parse_error);
    if (!merge_team_file(team, v, path, fs::path(path).parent_path().string(), error)) return false;
    team.files.push_back(path);
  }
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
  if (!p.empty() || !m.empty()) {
    const std::string id = p.empty() ? base.provider : p;
    std::string chosen = m;
    // Not $SERANE_MODEL: that is the main session's choice, which may be another provider's model.
    if (chosen.empty()) {
      const Provider* found = find_provider(id);
      if (!found) return fail(error, "unknown provider " + id);
      chosen = id == base.provider || found->id == base.provider ? base.model : found->models[0].id;
    }
    if (!set_provider(out, id, chosen, error)) return false;
    if (out.model != base.model || out.provider != base.provider) out.context_window = 0;
  }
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
    std::string ids;
    for (const AcpAgentSpec& a : agents) ids += (ids.empty() ? "" : ", ") + a.id;
    return fail(error, "unknown agent " + visible(id) + " (choose from " + ids + ")");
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
  std::string where = role.agent;
  if (!role.agent.empty()) {
    const std::vector<AcpAgentSpec> agents = acp_agents();
    if (const AcpAgentSpec* a = find_acp_agent(agents, role.agent)) where = a->label;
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
    std::string where, problem;
    if (r.name == "orchestrator") {
      where = base.provider + "/" + base.model + " (" + base.effort + ")";
    } else if (!r.agent.empty()) {
      AcpAgentSpec agent;
      where = child_agent(r.agent, agent, problem) ? role_runs_on(r) + (r.edits ? "" : "  read-only") : "not ready: " + problem;
    } else {
      Config c;
      if (child_config(base, r, "", "", "", c, problem)) where = c.provider + "/" + c.model + " (" + c.effort + ")";
      else where = "not ready: " + problem;
    }
    std::string tools;
    for (const std::string& t : r.tools) tools += (tools.empty() ? "" : ",") + t;
    out.push_back(r.name + "  " + visible(where) + (tools.empty() ? "" : "  tools " + tools) + "  [" + visible(r.source) + "]\n    " +
                  visible(r.description));
  }
  return out;
}

}  // namespace ax
