// An interactive session: the agent, switching between saved conversations, and the commands
// the user can type (/undo, /resume, ...). Every interface uses this, and shows what it prints
// through Term: the text interface (run_text, below) prints it, the pixel one draws it.
#pragma once

#include <memory>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "agent.hpp"
#include "choices.hpp"
#include "history.hpp"
#include "mcp.hpp"
#include "session.hpp"
#include "term_ui.hpp"

namespace ax {

constexpr size_t kListed = 20;  // conversations shown at once in an interactive list

// What to continue, and how.
struct Open {
  std::string id;
  bool fork = false, ours = false;      // see SessionLog::fork
  size_t turns = 0;                     // for a fork: how many to keep (0 for all of them)
  std::string provider, model, effort;  // chosen by the user ("" to keep the saved ones)
};

// Opens or forks a saved conversation and sets cfg up for it. Everything else that can fail
// is checked first, so a fork isn't left behind.
bool open_session(const Open& what, Config& cfg, std::unique_ptr<SessionLog>& log, SavedSession& saved, std::string& error);
// Lets the user look at conversations and choose one to continue, in a text terminal. Returns its id, or "" if they didn't.
std::string choose_session(const std::vector<SessionInfo>& sessions, Term& term);

struct CommandInfo {
  std::string name, about;
};
// The commands a session runs. They wait until the turn ends if they're queued.
const std::vector<CommandInfo>& session_commands();
bool is_command(const std::string& text);
// Adds one, such as a plugin's. Only before the session starts: other threads read the list.
void add_session_command(CommandInfo command);

class Repl {
 public:
  Repl(Term& term, McpManager& mcp, Frontend& fe, std::unique_ptr<Agent> agent);

  // Replaced by /resume, /fork and /handoff, so don't keep it.
  Agent& agent() { return *agent_; }
  Term& term() { return term_; }
  Frontend& frontend() { return *fe_; }
  // Where the agent reports to, from now on.
  void set_frontend(Frontend& fe);
  // Whether /resume with nothing after it may ask which conversation, in the text terminal.
  bool may_pick = true;
  // Present choices without blocking the agent thread. The frontend submits the selected command.
  std::function<void(Choices)> present_choices;

  // Runs `input` if it's one of the commands, and returns true. `quit` is set for /exit.
  bool command(const std::string& input, bool& quit);
  // Adds a past conversation to what goes with the next prompt, and says so.
  bool attach(const Reference& ref, std::string& error);
  // A message that came with a command, to run as the next prompt ("" if none). Takes it.
  std::string take_message() { return std::exchange(message_, {}); }
  void print_start();
  void print_continuing(const std::string& title, const std::string& forked_from);
  // Says what ends with the session, and how to continue it.
  void finish(const std::vector<std::string>& unsent);

 private:
  bool history_command(const std::string& input);
  bool settings_command(const std::string& input);
  bool restore_choices();
  bool handoff_command(const std::string& input);
  void list_handoffs();
  void hand_off(const std::string& provider, const std::string& model, const std::string& message);
  void continue_with(const Open& next);
  void warn(const std::string& why);

  Term& term_;
  McpManager& mcp_;
  Frontend* fe_;
  std::unique_ptr<Agent> agent_;
  std::vector<SessionInfo> shown_;  // the last list, for its numbers
  std::vector<std::string> shown_models_;
  std::string message_;  // see take_message()
};

// The text interface: reads prompts and commands from the terminal until the user quits.
void run_text(Repl& repl, TerminalFrontend& fe);

}  // namespace ax
