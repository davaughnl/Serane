// Plugins are folders with a plugin.json that may bring skills, commands, MCP servers and hooks those servers answer.
// Skills also load on their own from skills folders (see load_plugins).
// Their code runs only in the servers' processes. See docs/plugins.md. A new kind of contribution needs a field in
// Plugin and a loader in kLoaders (plugins.cpp).
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "hooks.hpp"
#include "mcp.hpp"

namespace ax {

// The model sees a skill's name and description, and reads the file when a task needs it.
struct Skill {
  std::string name, description;
  std::string path;  // of its SKILL.md, links resolved
  bool project = false;  // from the project's skills folders
};

// A slash command: sends `body` as a prompt, or a plugin server answers it without the model.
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

// Immutable once loaded, so agents on other threads can share it.
class PluginSet {
 public:
  PluginSet(std::vector<Plugin> plugins, std::vector<Skill> folder_skills)
      : plugins_(std::move(plugins)), folder_skills_(std::move(folder_skills)) {}
  const std::vector<Plugin>& plugins() const { return plugins_; }
  // What typing `text` sends, if it starts with one of the commands; "" if it doesn't.
  std::string expand(const std::string& text) const;
  // The command in `text` that a server answers, with what was typed after it; null if it is none.
  const PluginCommand* answered(const std::string& text, std::string& arguments) const;
  // What the model is told about the skills, or "" if there are none.
  std::string skill_catalog() const;
  // Every skill: those from the skills folders, then the plugins'.
  std::vector<Skill> skills() const;
  // Whether `path` is in a skill's folder once links are followed, so reading it needs no approval.
  bool in_skill(const std::string& path) const;

 private:
  std::vector<Plugin> plugins_;
  std::vector<Skill> folder_skills_;
};

struct PluginOptions {
  // Asks the user about a project plugin that is new, or has changed since they approved it. Without it, those are skipped.
  std::function<bool(const Plugin&)> approve;
  // Command names (with the slash) that something else has. A plugin's command is then /<plugin>:<name>.
  std::function<bool(const std::string&)> taken;
  // Asks whether to trust the folder for the project's skills. Without it, they are skipped until it is trusted.
  std::function<bool(const std::vector<Skill>&)> trust_skills;
  bool plugins = true, skills = true;  // which of the two to load
};

// Loads ~/.serane/plugins/* and <cwd>/.serane/plugins/*, and the skills (folders with a SKILL.md) in .serane/skills
// and .agents/skills under home and cwd. Null if there is none of either.
std::shared_ptr<const PluginSet> load_plugins(const std::string& cwd, const PluginOptions& options,
                                              std::vector<std::string>& warnings);
// Reads one plugin's folder. Runs nothing. `cwd` is the project its servers are told about.
bool read_plugin(const std::string& dir, const std::string& cwd, Plugin& out, std::string& error,
                 std::vector<std::string>& warnings);
// A digest of every file in the folder, or "" with why there can't be one, such as a link that leads out of it.
std::string plugin_digest(const std::string& dir, std::string& error);

bool valid_plugin_name(const std::string& name);  // lowercase letters, digits and dashes
std::string user_plugin_dir();                    // ~/.serane/plugins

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
