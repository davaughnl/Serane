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

bool edit(const std::string& path, const std::function<void(Value&)>& change, std::string& error) {
  Value root{json::Object{}};
  std::error_code ec;
  if (std::filesystem::exists(path, ec)) {
    std::string text;
    if (!read_all(path, text, error)) return false;
    if (!json::try_parse(text, root, &error)) {
      error = path + ": " + error;
      return false;
    }
    if (!root.is_object()) {
      error = path + " must hold a JSON object";
      return false;
    }
  }
  change(root);
  TeamConfig check = builtin_team();
  if (!merge_team_file(check, root, path, std::filesystem::path(path).parent_path().string(), error)) return false;
  std::string text;
  pretty(root, "", text);
  return write_all(path, text + "\n", error);
}

// The tools of a role on a provider's model. Without the writing tools, bash may only read (see ToolPolicy).
// Null leaves the role its default.
Value tools_for(const Role& role, bool edits) {
  if (edits && role.name == "worker") return Value();
  const std::vector<std::string> tools =
      edits ? builtin_team().find("worker")->tools : std::vector<std::string>{"read_file", "bash"};
  return Value(json::Array(tools.begin(), tools.end()));
}

Value or_null(const std::string& s) { return s.empty() ? Value() : Value(s); }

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
    Value role = object_or_empty(roles[name]);
    for (const auto& [key, value] : fields) {
      if (value.is_null()) role = without(role, key);
      else role.set(key, value);
    }
    roles.set(name, std::move(role));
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
  std::string name;
  for (char c : typed) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    const bool digit = c >= '0' && c <= '9';
    if ((c >= 'a' && c <= 'z') || (digit && !name.empty())) name += c;
    else if (!name.empty() && name.back() != '-') name += '-';
  }
  if (name.size() > 28) name.resize(28);
  while (!name.empty() && name.back() == '-') name.pop_back();
  if (name.empty()) return name;
  std::string free = name;
  for (int n = 2; team.find(free); ++n) free = name + "-" + std::to_string(n);
  return free;
}

}  // namespace ax
