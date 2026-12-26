// An interactive session shared by every interface: the agent, its saved conversations and the slash commands.
// Output goes through Term.
#pragma once

#include <chrono>
#include <memory>
#include <mutex>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "agent.hpp"
#include "choices.hpp"
#include "dialog.hpp"
#include "history.hpp"
#include "mcp.hpp"
#include "model_list.hpp"
#include "session.hpp"
#include "session_status.hpp"
#include "term_ui.hpp"

namespace ax {

struct PluginCommand;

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
// The number `text` is, if it is nothing but one.
std::optional<size_t> as_number(std::string_view text);
// Text-terminal picker, with viewing. Returns the chosen id, or "".
std::string choose_session(const std::vector<SessionInfo>& sessions, Term& term);

struct CommandInfo {
  std::string name, about, args{};
};
// The commands a session runs. They wait until the turn ends if they're queued.
const std::vector<CommandInfo>& session_commands();
bool is_command(const std::string& text);
// Adds one, such as a plugin's. Only before the session starts: other threads read the list.
void add_session_command(CommandInfo command);

class Repl {
 public:
  Repl(Term& term, McpManager& mcp, Frontend& fe, std::unique_ptr<Agent> agent);
  ~Repl();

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
  // For commands that ask as they go, such as /model, /login and /team. Null if nobody can be asked.
  Dialog* dialog = nullptr;

  // What the terminal is told about this session.
  SessionStatus& status() { return status_; }
  // Lets the terminal bring this session back, by running `program` with the open conversation.
  void allow_resume(std::string program);
  // Agent::run_user_turn() and run_woken_turn(), with the terminal told.
  std::string run_user_turn(const std::string& input);
  std::string run_woken_turn(const std::string& note);

  // Runs `input` if it's one of the commands, and returns true. `quit` is set for /exit.
  bool command(const std::string& input, bool& quit);
  // Adds a past conversation to what goes with the next prompt, and says so.
  bool attach(const Reference& ref, std::string& error);
  // A message that came with a command, to run as the next prompt ("" if none). Takes it.
  std::string take_message() { return std::exchange(message_, {}); }
  // Before the session starts: its first prompt.
  void set_message(std::string message) { message_ = std::move(message); }
  // /login or /model if one must run before the first message, else "".
  std::string setup_command() const;
  // The models of every connected provider, or null if the user stopped it. Kept for a few minutes.
  const ModelList* models();
  // Lets the user choose a model, of `provider` or of any that is connected, and uses it from now on.
  void choose_model(std::string provider = "");
  // Connects a provider, which the user chooses unless `id` names it. Returns its id, or "".
  std::string connect(const std::string& id = "");
  void print_start();
  void print_continuing(const std::string& title, const std::string& forked_from);
  // Says what ends with the session, and how to continue it.
  void finish(const std::vector<std::string>& unsent);

 private:
  bool run_command(const std::string& input, bool& quit);
  bool session_command(const std::string& input);
  bool undo_commands(const std::string& input);
  std::string run_turn(const std::function<std::string()>& turn);
  bool history_command(const std::string& input);
  void list_history(const std::string& arg);
  void show_chat(const std::string& arg);
  void reopen_command(bool fork, const std::string& arg);  // /resume and /fork
  void fork_here(const std::string& arg);
  std::string pick_to_resume();
  void attach_command(const std::string& arg);
  void detach_all();
  void approvals_command(const std::string& arg);  // /approvals
  void effort_command(const std::string& arg);     // /effort
  bool settings_command(const std::string& input);
  bool model_command(const std::string& input);
  void login_command(const std::string& name, const std::string& arg);  // /login and /logout
  void model_by_name(const std::string& arg);                           // /model with a number, id or provider:id
  void list_models_as_text();
  bool plugin_command(const std::string& input);
  void ask_plugin(const PluginCommand& command, const std::string& arguments);
  void answer_plugins();
  void set_agent(std::unique_ptr<Agent> next);
  void switch_model(const std::string& provider, const std::string& model);
  bool use_model(const std::string& provider, const std::string& model);
  // Carries what the user has set up over to a new agent, and the conversation too if it is handed off.
  void replace_agent(const Config& next, const Handoff* handoff = nullptr);
  bool restore_choices();
  bool handoff_command(const std::string& input);
  void list_handoffs();
  void hand_off(const std::string& provider, const std::string& model, const std::string& message);
  void continue_with(const Open& next);
  void warn(const std::string& why);

  Term& term_;
  McpManager& mcp_;
  Frontend* fe_;
  std::mutex agent_mu_;  // held to change agent_, and by other threads to use it
  std::unique_ptr<Agent> agent_;
  std::vector<SessionInfo> shown_;  // the last list, for its numbers
  std::optional<ModelList> listed_;  // the last one, for /model's numbers
  std::chrono::steady_clock::time_point listed_at_;
  std::string message_;  // see take_message()
  SessionStatus status_;
};

// The text interface: reads prompts and commands from the terminal until the user quits.
void run_text(Repl& repl, TerminalFrontend& fe);

}  // namespace ax
