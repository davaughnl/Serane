// Plugins: folders that add to pikachu without being built into it. Each has a plugin.json, and may bring
// skills (skills/<name>/SKILL.md), commands (commands/<name>.md, or "commands" in plugin.json), MCP servers ("mcpServers") and
// hooks that those servers answer ("hooks", see hooks.hpp).
// Code runs only in those servers' own processes, never in this one. See docs/plugins.md.
//
// To add a kind of contribution: a field in Plugin, and a loader in kLoaders (plugins.cpp).
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "hooks.hpp"
#include "mcp.hpp"

namespace ax {

// Instructions for one kind of task. The model is told its name and description, and reads the file when it needs it.
struct Skill {
  std::string name, description;
  std::string path;  // of its SKILL.md, links resolved
};

// Something the user types: it sends a prompt (`body`), or one of the plugin's servers answers it, without the model.
struct PluginCommand {
  std::string name;  // with the slash
  std::string about, body;
  std::string own_name, server, source;  // for one that a server answers: its name in plugin.json, and which server
};

struct Plugin {
  std::string name, version, description;
  std::string dir;       // links resolved
  bool project = false;  // from the project, so the user must have approved exactly what is in it
  std::vector<Skill> skills;
  std::vector<PluginCommand> commands;
  std::vector<McpServerConfig> servers;
  std::vector<Hook> hooks;  // answered by one of the servers
};

// The plugins a session uses. It doesn't change once loaded, so agents on other threads can share it.
class PluginSet {
 public:
  explicit PluginSet(std::vector<Plugin> plugins) : plugins_(std::move(plugins)) {}
  const std::vector<Plugin>& plugins() const { return plugins_; }
  // What typing `text` sends, if it starts with one of the commands; "" if it doesn't.
  std::string expand(const std::string& text) const;
  // The command in `text` that a server answers, with what was typed after it; null if it is none.
  const PluginCommand* answered(const std::string& text, std::string& arguments) const;
  // What the model is told about the skills, or "" if there are none.
  std::string skill_catalog() const;
  // Whether `path` is in a skill's folder once links are followed, so reading it needs no approval.
  bool in_skill(const std::string& path) const;

 private:
  std::vector<Plugin> plugins_;
};

struct PluginOptions {
  // Asks the user about a project plugin that is new, or has changed since they approved it. Without it, those are skipped.
  std::function<bool(const Plugin&)> approve;
  // Command names (with the slash) that something else has. A plugin's command is then /<plugin>:<name>.
  std::function<bool(const std::string&)> taken;
};

// Loads ~/.pikachu/plugins/* and <cwd>/.pikachu/plugins/*. Null if there are none.
std::shared_ptr<const PluginSet> load_plugins(const std::string& cwd, const PluginOptions& options,
                                              std::vector<std::string>& warnings);
// Reads one plugin's folder. Runs nothing. `cwd` is the project its servers are told about.
bool read_plugin(const std::string& dir, const std::string& cwd, Plugin& out, std::string& error,
                 std::vector<std::string>& warnings);
// A digest of every file in the folder, or "" with why there can't be one, such as a link that leads out of it.
std::string plugin_digest(const std::string& dir, std::string& error);

bool valid_plugin_name(const std::string& name);  // lowercase letters, digits and dashes
std::string user_plugin_dir();                    // ~/.pikachu/plugins

// A Markdown file's `key: value` header between --- lines, and what follows it.
struct FrontMatter {
  std::vector<std::pair<std::string, std::string>> fields;
  std::string body;
  std::string get(const std::string& key) const;  // "" if it isn't there
};
FrontMatter parse_front_matter(const std::string& text);
// Puts what was typed after a command into its text: $ARGUMENTS is all of it, $1 to $9 its words. Added at the
// end if the text uses neither.
std::string fill_arguments(const std::string& body, const std::string& args);

}  // namespace ax
