#include "team_file.hpp"

#include <cstdlib>
#include <filesystem>
#include <functional>

#include "file_io.hpp"
#include "rpc.hpp"

namespace ax {
using json::Value;

namespace {

// People edit this file too, so objects are indented. Lists stay on one line.
void pretty(const Value& v, const std::string& indent, std::string& out) {
  if (!v.is_object() || v.members().empty()) return v.dump_to(out);
  const std::string inner = indent + "  ";
  const char* separator = "{\n";
  for (const auto& [key, value] : v.members()) {
    out += separator + inner;
    json::escape_to(out, key);
    out += ": ";
    pretty(value, inner, out);
    separator = ",\n";
  }
  out += "\n" + indent + "}";
}

Value without(const Value& object, const std::string& name) {
  json::Object out;
  for (const auto& [key, value] : object.members())
    if (key != name) out.emplace_back(key, value);
  return Value(std::move(out));
}

Value object_or_empty(const Value& v) { return v.is_object() ? v : Value(json::Object{}); }

// The file's object, or an empty one if there is no file yet.
bool load(const std::string& path, Value& root, std::string& error) {
  root = Value(json::Object{});
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) return true;
  std::string text;
  if (!read_all(path, text, error)) return false;
  if (!json::try_parse(text, root, &error)) {
    error = path + ": " + error;
    return false;
  }
  if (root.is_object()) return true;
  error = path + " must hold a JSON object";
  return false;
}

// Whether serane would accept `root` as the team file at `path`.
bool valid(const std::string& path, const Value& root, std::string& error) {
  TeamConfig check = builtin_team();
  return merge_team_file(check, root, path, std::filesystem::path(path).parent_path().string(), error);
}

bool edit(const std::string& path, const std::function<void(Value&)>& change, std::string& error) {
  Value root;
  if (!load(path, root, error)) return false;
  change(root);
  if (!valid(path, root, error)) return false;
  std::string text;
  pretty(root, "", text);
  return write_all(path, text + "\n", error);
}

// `role` with the fields changed.
Value changed(Value role, const Fields& fields) {
  for (const auto& [key, value] : fields) {
    if (value.is_null()) role = without(role, key);
    else role.set(key, value);
  }
  return role;
}

// The tools of a role on a provider's model. Without the writing tools, bash may only read (see ToolPolicy).
// Null leaves the role its default.
Value tools_for(const Role& role, bool edits) {
  std::vector<std::string> tools{"read_file", "bash"};
  if (edits) {
    if (role.name == "worker") return Value();
    tools = builtin_team().find("worker")->tools;
  }
  return Value(json::Array(tools.begin(), tools.end()));
}

Value or_null(const std::string& s) { return s.empty() ? Value() : Value(s); }

// What was typed in lower case, with each run of anything but letters and digits as one dash. It starts with a
// letter, is at most 28 characters, and doesn't end with a dash.
std::string slug(const std::string& typed) {
  constexpr size_t kMaxName = 28;
  std::string name;
  bool gap = false;  // something was skipped since the last character kept
  for (char c : typed) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    const bool letter = c >= 'a' && c <= 'z', digit = c >= '0' && c <= '9';
    if (letter || (digit && !name.empty())) {
      if (gap) name += '-';
      name += c;
      gap = false;
    } else {
      gap = !name.empty();
    }
  }
  if (name.size() > kMaxName) name.resize(kMaxName);
  while (name.ends_with('-')) name.pop_back();
  return name;
}

}  // namespace

std::string user_team_file() {
  const char* custom = std::getenv("SERANE_TEAM_FILE");
  return expand_home(custom && *custom ? custom : "~/.serane/team.json");
}

std::string role_file(const Role& role) {
  return role.source.empty() || role.source == "built-in" ? user_team_file() : role.source;
}

bool set_role(const std::string& path, const std::string& name, const Fields& fields, std::string& error) {
  return edit(path, [&](Value& root) {
    Value roles = object_or_empty(root["roles"]);
    roles.set(name, changed(object_or_empty(roles[name]), fields));
    root.set("roles", std::move(roles));
  }, error);
}

bool remove_role(const std::string& path, const std::string& name, std::string& error) {
  return edit(path, [&](Value& root) {
    if (root["roles"].is_object()) root.set("roles", without(root["roles"], name));
  }, error);
}

bool set_team_enabled(const std::string& path, bool on, std::string& error) {
  return edit(path, [&](Value& root) { root.set("enabled", on); }, error);
}

Fields runs_on_fields(const Role& role, const RunsOn& where) {
  const bool edits = writes(role);
  if (!where.agent.empty())
    return {{"agent", where.agent}, {"provider", Value()}, {"model", or_null(where.model)}, {"effort", Value()},
            {"tools", Value()}, {"maxTurns", Value()}, {"edits", edits}};
  Fields out = {{"agent", Value()}, {"edits", Value()}, {"provider", or_null(where.provider)},
                {"model", or_null(where.model)}, {"effort", Value()}};
  // A role leaving another agent had that agent's tools, so it needs its own.
  if (!role.agent.empty()) out.emplace_back("tools", tools_for(role, edits));
  return out;
}

Fields edits_fields(const Role& role, bool edits) {
  if (!role.agent.empty()) return {{"edits", edits}};
  return {{"tools", tools_for(role, edits)}};
}

std::string role_name(const std::string& typed, const TeamConfig& team) {
  const std::string name = slug(typed);
  if (name.empty()) return name;
  std::string free = name;
  for (int n = 2; team.find(free); ++n) free = name + "-" + std::to_string(n);
  return free;
}

}  // namespace ax
