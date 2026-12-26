#include "permissions.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>

#include "credentials.hpp"
#include "file_io.hpp"
#include "mcp.hpp"
#include "tools.hpp"

namespace ax {

namespace {

using json::Array;
using json::Object;
using json::Value;

std::mutex mu;
std::map<std::string, std::set<std::string>> unsaved;  // rules that couldn't be written last for this run

std::string rules_path() { return serane_dir() + "/permissions.json"; }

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

// A saved key in the words the question used.
std::string described(const std::string& key) {
  if (key.starts_with("bash=")) return "this exact command: " + key.substr(5);
  if (key.starts_with("bash:")) return "`" + key.substr(5) + " …` commands";
  if (key == "write_file" || key == "edit_file") return key + " on ordinary files in this folder";
  if (key.starts_with("mcp__")) return "all " + key + " calls";
  return key;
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

std::vector<std::string> permissions_command(const std::string& cwd, const std::string& input) {
  const std::lock_guard lock(mu);
  std::vector<std::string> out;
  const std::vector<std::string> rules = read_rules(cwd);
  if (input == "/permissions") {
    for (size_t i = 0; i < rules.size(); ++i)
      out.push_back(std::to_string(i + 1) + ". " + visible(described(rules[i])));
    out.push_back(rules.empty() ? "nothing is allowed for good in this folder"
                                : "/permissions remove <number>|all asks about them again");
    return out;
  }
  const std::string which = input.starts_with("/permissions remove ") ? input.substr(20) : "";
  size_t n = 0;
  const auto [end, err] = std::from_chars(which.data(), which.data() + which.size(), n);
  const bool numbered = err == std::errc() && end == which.data() + which.size() && n >= 1 && n <= rules.size();
  if (which != "all" && !numbered) return {"usage: /permissions [remove <number>|all]"};
  const std::string one = numbered ? rules[n - 1] : "";
  if (!drop_rules(cwd, [&](const std::string& key) { return which == "all" || key == one; }))
    return {"couldn't write " + rules_path()};
  return {numbered ? "removed " + visible(described(one)) : "removed all of them"};
}

}  // namespace ax
