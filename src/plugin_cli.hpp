// Plugins in the terminal: loading them for a session, `pikachu plugin` and /plugins.
#pragma once

#include <memory>
#include <string>
#include <vector>

namespace ax {

class PluginSet;
class Term;

// Loads the plugins for a session, prints what is wrong with any, and adds their commands to the session's.
// With `may_ask`, the user is asked about project plugins they haven't approved.
std::shared_ptr<const PluginSet> load_session_plugins(const std::string& cwd, Term& term, bool may_ask);
// `pikachu plugin add | list | remove`. Returns the exit status. `yes`: don't ask.
int plugin_cli(const std::vector<std::string>& args, const std::string& cwd, bool yes, Term& term);
// /plugins: what this session uses.
void print_plugins(Term& term, const PluginSet* plugins);

}  // namespace ax
