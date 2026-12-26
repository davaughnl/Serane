#include "permissions.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>

#include "credentials.hpp"
#include "digest.hpp"
#include "file_io.hpp"
#include "tools.hpp"

namespace ax {

namespace {

using json::Array;
using json::Object;
using json::Value;

std::mutex mu;
std::map<std::string, std::set<std::string>> unsaved;  // rules that couldn't be written last for this run

std::string rules_path() { return serane_dir() + "/permissions.json"; }
std::string trust_path() { return serane_dir() + "/mcp_trust.json"; }

Value load(const std::string& path) {
  Value all;
  return json::try_parse(read_text_or_empty(path), all) && all.is_object() ? all : Value(Object{});
}

// Sets or, with an empty `value`, drops one folder's entry. A file that isn't ours to read is left alone.
bool store(const std::string& path, const std::string& cwd, Value value) {
  const std::string text = read_text_or_empty(path);
  Value all;
  if (!text.empty() && (!json::try_parse(text, all) || !all.is_object())) return false;
  Object kept;
  for (const auto& member : all.members())
    if (member.first != cwd) kept.push_back(member);
  if (value.size()) kept.emplace_back(cwd, std::move(value));
  std::error_code ec;
  std::filesystem::create_directories(serane_dir(), ec);
  std::string error;
  return make_private(path, error) && write_all(path, Value(std::move(kept)).dump() + "\n", error);
}

std::vector<std::string> read_rules(const std::string& cwd) {
  std::set<std::string> rules = unsaved[cwd];
  const Value all = load(rules_path());
  for (const Value& key : all[cwd].items()) rules.insert(key.as_str());
  return {rules.begin(), rules.end()};
}

template <class Drop>
bool drop_rules(const std::string& cwd, Drop drop) {
  Array kept;
  for (const std::string& key : read_rules(cwd))
    if (!drop(key)) kept.emplace_back(key);
  std::erase_if(unsaved[cwd], drop);
  return store(rules_path(), cwd, Value(std::move(kept)));
}

// A server's definition that changed, or is gone, takes the rules for its tools with it.
void forget_server_rules(const std::string& cwd, const std::string& server) {
  // Both ids it can run under. Where two names share one (a.b, a_b), this drops more, so it asks again.
  drop_rules(cwd, [id = "mcp__" + mcp_server_id(server) + "__", other = "mcp__" + mcp_other_id(server) + "__"](
                      const std::string& key) { return key.starts_with(id) || key.starts_with(other); });
}

// An entry as it is remembered: env and header values may be secrets, so only their digests are. Fields are
// sorted, so that rearranging the file is not a change.
Value remembered_entry(const McpServerConfig& server) {
  Value entry;
  json::try_parse(server.entry, entry);
  Object out;
  for (const auto& [field, value] : entry.members()) {
    if (field != "env" && field != "headers") {
      out.emplace_back(field, value);
      continue;
    }
    Object hashed;
    for (const auto& [name, secret] : value.members()) {
      std::string hex;
      for (const unsigned char byte : sha256(secret.dump())) {
        hex += "0123456789abcdef"[byte >> 4];
        hex += "0123456789abcdef"[byte & 15];
      }
      hashed.emplace_back(name, std::move(hex));
    }
    std::ranges::sort(hashed, {}, &json::Member::first);
    out.emplace_back(field, Value(std::move(hashed)));
  }
  std::ranges::sort(out, {}, &json::Member::first);
  return Value(std::move(out));
}

// One line for each field that differs.
std::string differences(const std::string& name, const Value& was, const Value& now) {
  std::set<std::string> fields;
  for (const auto& member : was.members()) fields.insert(member.first);
  for (const auto& member : now.members()) fields.insert(member.first);
  std::string out;
  for (const std::string& field : fields) {
    const std::string before = was[field].dump(), after = now[field].dump();
    if (before == after) continue;
    out += "  " + visible(name) + ": " + visible(field);
    if (field == "env" || field == "headers") out += " changed\n";
    else out += " was " + visible(before) + ", now " + visible(after) + "\n";
  }
  return out;
}

// A saved key in the words the question used.
std::string described(const std::string& key) {
  if (key.starts_with("bash=")) return "this exact command: " + key.substr(5);
  if (key.starts_with("bash:")) return "`" + key.substr(5) + " …` commands";
  if (key == "write_file" || key == "edit_file") return key + " on ordinary files in this folder";
  if (key.starts_with("mcp__")) return "all " + key + " calls";
  return key;
}

// What a server runs or connects to, as the file says it (so ${VAR}s stay names).
std::string summary(const Value& entry) {
  if (!entry["url"].as_str().empty()) return entry["url"].as_str();
  std::string out = entry["command"].as_str();
  for (const Value& arg : entry["args"].items()) out += " " + arg.as_str();
  return out;
}

void revoke(const std::string& cwd, const std::string& which, std::vector<std::string>& out) {
  Object kept;
  const Value saved = load(trust_path())[cwd];
  for (const auto& [name, entry] : saved.members()) {
    if (which != "all" && which != name) {
      kept.emplace_back(name, entry);
      continue;
    }
    forget_server_rules(cwd, name);
    out.push_back("no longer trusted: " + visible(name));
  }
  if (out.empty()) {
    out.push_back("no trusted MCP server " + visible(which) + " in this folder");
    return;
  }
  const bool none = kept.empty();
  if (!store(trust_path(), cwd, Value(std::move(kept)))) {
    out = {"couldn't write " + trust_path()};
    return;
  }
  if (none) {  // the folder's line in `trusted` goes too
    std::string lines, error, line;
    const std::string text = read_text_or_empty(serane_dir() + "/trusted");
    for (size_t at = 0, end = 0; at < text.size(); at = end + 1) {
      end = std::min(text.find('\n', at), text.size());
      if (line = text.substr(at, end - at); line != cwd) lines += line + "\n";
    }
    write_all(serane_dir() + "/trusted", lines, error);
  }
  out.push_back("serane asks again when it next starts; a server already running stays until you exit");
}

}  // namespace

std::vector<std::string> saved_permissions(const std::string& cwd) {
  const std::lock_guard lock(mu);
  return read_rules(cwd);
}

void save_permission(const std::string& cwd, const std::string& key) {
  if (key.empty()) return;
  const std::lock_guard lock(mu);
  std::vector<std::string> rules = read_rules(cwd);
  if (std::ranges::find(rules, key) != rules.end()) return;
  Array all(rules.begin(), rules.end());
  all.emplace_back(key);
  if (!store(rules_path(), cwd, Value(std::move(all)))) unsaved[cwd].insert(key);
}

std::optional<std::string> server_changes(const std::string& cwd, const std::vector<McpServerConfig>& servers) {
  const Value saved = load(trust_path())[cwd];
  bool trusted = true;
  std::string changes;
  for (const McpServerConfig& s : servers) {
    const Value now = remembered_entry(s);
    const Value* was = saved.find(s.name);
    if (was && was->dump() == now.dump()) continue;
    trusted = false;
    if (was) changes += differences(s.name, *was, now);
    else if (saved.size() || project_trusted(cwd))
      changes += "  " + visible(s.name) + ": " + visible(summary(now)) + "\n";
  }
  if (trusted) return std::nullopt;
  return changes;
}

void forget_tool_rules(const std::string& cwd, const std::vector<McpServerConfig>& servers) {
  const std::lock_guard lock(mu);
  for (const McpServerConfig& s : servers) forget_server_rules(cwd, s.name);
}

void trust_servers(const std::string& cwd, const std::vector<McpServerConfig>& servers) {
  const std::lock_guard lock(mu);
  const Value saved = load(trust_path())[cwd];
  Object now;
  for (const McpServerConfig& s : servers) {
    Value entry = remembered_entry(s);
    if (const Value* was = saved.find(s.name); !was || was->dump() != entry.dump()) forget_server_rules(cwd, s.name);
    now.emplace_back(s.name, std::move(entry));
  }
  store(trust_path(), cwd, Value(std::move(now)));
}

std::vector<std::string> trusted_server_lines(const std::string& cwd) {
  std::vector<std::string> out;
  const Value saved = load(trust_path())[cwd];
  for (const auto& [name, entry] : saved.members())
    out.push_back("trusted for this folder: " + visible(name) + "  " + visible(summary(entry)));
  if (!out.empty()) out.push_back("/mcp revoke <name>|all stops trusting them");
  return out;
}

std::vector<std::string> permissions_command(const std::string& cwd, const std::string& input) {
  const std::lock_guard lock(mu);
  std::vector<std::string> out;
  if (input.starts_with("/mcp ")) {
    if (!input.starts_with("/mcp revoke ")) return {"usage: /mcp [list|revoke <name>|all]"};
    revoke(cwd, input.substr(12), out);
    return out;
  }
  const std::vector<std::string> rules = read_rules(cwd);
  if (input == "/permissions" || input == "/permissions list") {
    for (size_t i = 0; i < rules.size(); ++i)
      out.push_back(std::to_string(i + 1) + ". " + visible(described(rules[i])));
    out.push_back(rules.empty() ? "nothing is allowed for good in this folder"
                                : "/permissions revoke <number>|all asks about them again");
    return out;
  }
  std::string which;
  for (const std::string_view prefix : {"/permissions revoke ", "/permissions remove "})
    if (input.starts_with(prefix)) which = input.substr(prefix.size());
  size_t n = 0;
  const auto [end, err] = std::from_chars(which.data(), which.data() + which.size(), n);
  const bool numbered = err == std::errc() && end == which.data() + which.size() && n >= 1 && n <= rules.size();
  if (which != "all" && !numbered) return {"usage: /permissions [list|revoke <number>|all]"};
  const std::string one = numbered ? rules[n - 1] : "";
  if (!drop_rules(cwd, [&](const std::string& key) { return which == "all" || key == one; }))
    return {"couldn't write " + rules_path()};
  return {numbered ? "removed " + visible(described(one)) : "removed all of them"};
}

}  // namespace ax
