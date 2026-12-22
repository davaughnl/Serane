#include "team_file.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>

#include "file_io.hpp"
#include "rpc.hpp"

namespace ax {
using json::Value;

namespace {

// Indented, since people edit this file too. Short lists stay on one line.
void pretty(const Value& v, const std::string& indent, std::string& out) {
  if (!v.is_object() || v.members().empty()) return v.dump_to(out);
  out += "{\n";
  for (size_t i = 0; i < v.members().size(); ++i) {
    const auto& [key, value] = v.members()[i];
    out += indent + "  ";
    json::escape_to(out, key);
    out += ": ";
    pretty(value, indent + "  ", out);
    out += i + 1 < v.members().size() ? ",\n" : "\n";
  }
  out += indent + "}";
}

Value without(const Value& object, const std::string& name) {
  json::Object out;
  for (const auto& [key, value] : object.members())
    if (key != name) out.emplace_back(key, value);
  return Value(std::move(out));
}

bool edit(const std::string& path, const std::function<void(Value&)>& change, std::string& error) {
  Value root{json::Object{}};
  std::error_code ec;
  if (std::filesystem::exists(path, ec)) {
    std::string text;
    if (!read_all(path, text, error)) return false;
    if (!json::try_parse(text, root, &error)) { error = path + ": " + error; return false; }
    if (!root.is_object()) { error = path + " must hold a JSON object"; return false; }
  }
  change(root);
  TeamConfig check = builtin_team();
  if (!merge_team_file(check, root, path, std::filesystem::path(path).parent_path().string(), error)) return false;
  std::string text;
  pretty(root, "", text);
  return write_all(path, text + "\n", error);
}

Value names(const std::vector<std::string>& list) {
  json::Array out;
  for (const std::string& s : list) out.push_back(s);
  return Value(std::move(out));
}

// For a role on a provider's model. Without the tools that write, bash may only read (see ToolPolicy).
Value tools_for(const Role& role, bool edits) {
  const std::vector<std::string> all = builtin_team().find("worker")->tools;
  if (role.name == "worker" && edits) return Value();  // its default
  return edits ? names(all) : names({"read_file", "bash"});
}

}  // namespace

std::string user_team_file() {
  const char* custom = std::getenv("PIKACHU_TEAM_FILE");
  return expand_home(custom && *custom ? custom : "~/.pikachu/team.json");
}

std::string role_file(const Role& role) { return role.source.empty() || role.source == "built-in" ? user_team_file() : role.source; }

bool set_role(const std::string& path, const std::string& name, const Fields& fields, std::string& error) {
  return edit(path, [&](Value& root) {
    Value roles = root["roles"].is_object() ? root["roles"] : Value(json::Object{});
    Value role = roles[name].is_object() ? roles[name] : Value(json::Object{});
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
  auto or_none = [](const std::string& s) { return s.empty() ? Value() : Value(s); };
  if (!where.agent.empty())
    return {{"agent", where.agent}, {"provider", Value()}, {"model", or_none(where.model)}, {"effort", Value()},
            {"tools", Value()}, {"maxTurns", Value()}, {"edits", edits}};
  Fields out = {{"agent", Value()}, {"edits", Value()}, {"provider", or_none(where.provider)}, {"model", or_none(where.model)},
                {"effort", Value()}};
  if (!role.agent.empty()) out.emplace_back("tools", tools_for(role, edits));  // it had the other agent's own
  return out;
}

Fields edits_fields(const Role& role, bool edits) {
  if (!role.agent.empty()) return {{"edits", edits}};
  return {{"tools", tools_for(role, edits)}};
}

std::string role_name(const std::string& typed, const TeamConfig& team) {
  std::string name;
  for (const char c : typed) {
    const char l = c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
    if (l >= 'a' && l <= 'z') name += l;
    else if (l >= '0' && l <= '9' && !name.empty()) name += l;
    else if (!name.empty() && name.back() != '-') name += '-';
  }
  if (name.size() > 28) name.resize(28);
  while (!name.empty() && name.back() == '-') name.pop_back();
  if (name.empty()) return "";
  std::string free = name;
  for (int n = 2; team.find(free); ++n) free = name + "-" + std::to_string(n);
  return free;
}

}  // namespace ax
