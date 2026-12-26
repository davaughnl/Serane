// Plugins in the terminal: loading them for a session, `serane plugin` and /plugins.
#pragma once

#include <memory>
#include <string>
#include <vector>

namespace ax {

class PluginSet;
class Term;

// Loads and registers a session's plugins. `may_ask`: ask about new or changed project plugins.
std::shared_ptr<const PluginSet> load_session_plugins(const std::string& cwd, Term& term, bool may_ask,
                                                      bool with_plugins = true, bool with_skills = true);
// What /skills shows.
void print_skills(Term& term, const PluginSet* plugins);
// `serane plugin add | list | remove`. Returns the exit status. `yes`: don't ask.
int plugin_cli(const std::vector<std::string>& args, const std::string& cwd, bool yes, Term& term);
// /plugins: what this session uses.
void print_plugins(Term& term, const PluginSet* plugins);

}  // namespace ax
