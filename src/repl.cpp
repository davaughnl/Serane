#include "repl.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <limits>

#include "composer.hpp"
#include "digest.hpp"
#include "permissions.hpp"
#include "plugin_cli.hpp"
#include "plugins.hpp"
#include "process.hpp"
#include "provider.hpp"
#include "team_cli.hpp"
#include "util.hpp"
#include "undo.hpp"
#include "update_cli.hpp"
#include "wakes.hpp"

namespace ax {

namespace {
std::vector<CommandInfo>& command_list() {
  static std::vector<CommandInfo> c = {
      {"/help", "List session commands."},
      {"/undo", "Undo the file changes of the last turn."},
      {"/redo", "Reverse the last undo."},
      {"/restore", "List saved file states or restore one.", "[<id>]"},
      {"/history", "List saved conversations in this folder, or in all folders.", "[--all]"},
      {"/show", "Show this conversation or a saved one, with numbered turns.", "[<chat>]"},
      {"/resume", "Switch to a saved conversation in this folder.", "[<chat>]"},
      {"/fork", "Switch to a copy of this conversation, optionally keeping only its first turns.", "[<n>]"},
      {"/rename", "Rename this conversation.", "<title>"},
      {"/handoff", "Continue with another provider or model, using a summary of this conversation.", "[<provider>[:<model>]] [<message>]"},
      {"/attach", "List attachments or add a saved conversation to your next message.", "[<chat>]"},
      {"/detach", "Clear the attachments for your next message."},
      {"/compact", "Summarize this conversation to free up context."},
      {"/clear", "Start a new conversation."},
      {"/usage", "Show tokens and cost for this session. serane usage shows the full log."},
      {"/model", "List or switch models.", "[<number>|<id>|<provider>:<id>]"},
      {"/login", "Connect a provider or add its API key.", "[<provider>]"},
      {"/logout", "Disconnect a provider.", "[<provider>]"},
      {"/effort", "Show or change reasoning effort.", "[<level>]"},
      {"/approvals", "Show or change what runs without asking.", "[" + approval_mode_names() + "]"},
      {"/ps", "List processes started by the model."},
      {"/stop", "Stop a process listed by /ps.", "<id>"},
      {"/mcp", "Show this session's MCP servers or revoke project trust.", "[list|revoke <name>|all]"},
      {"/permissions", "List or revoke the rules saved by Don't ask again in this folder.", "[list|revoke <number>|all]"},
      {"/plugins", "List plugins in use. To manage installs, use serane plugin."},
      {"/skills", "List skills the model can use."},
      {"/wakes", "List or cancel wake rules for this session.", "[off]"},
      {"/team", "Set up team roles, or turn team mode on or off.", "[on|off]"},
      {"/update", "Install the latest released version of Serane."},
      {"/exit", "End this session."},
  };
  return c;
}
// Saved conversations to pick from: choosing one runs `command` with its id. `except` is left out.
std::string syntax(const CommandInfo& command) {
  return command.args.empty() ? command.name : command.name + " " + command.args;
}

Choices session_choices(const char* title, const std::vector<SessionInfo>& sessions, const std::string& command,
                        const std::string& except = "-") {
  Choices choices{title};
  for (const auto& s : sessions)
    if (s.id != except)
      choices.items.push_back({s.title.empty() ? s.id : s.title, s.provider + " · " + s.model, command + " " + s.id});
  return choices;
}

// The last part of a reply, cut between characters.
std::string tail_of(std::string reply) {
  constexpr size_t kShown = 1500;
  if (reply.size() <= kShown) return reply;
  size_t cut = reply.size() - kShown;
  while (cut < reply.size() && (static_cast<unsigned char>(reply[cut]) & 0xC0) == 0x80) ++cut;
  return "…" + reply.substr(cut);
}

// The saved conversations as a numbered list. Returns those that got a number.
std::vector<SessionInfo> numbered(Term& term, std::vector<SessionInfo> sessions, bool everywhere) {
  print_sessions(term, sessions, kListed, everywhere);
  sessions.resize(std::min(sessions.size(), kListed));
  return sessions;
}

bool any_of_names(const std::string& word, std::initializer_list<std::string_view> names) {
  return std::find(names.begin(), names.end(), word) != names.end();
}

void print_all(Term& term, const std::vector<std::string>& lines, const char* none) {
  if (lines.empty()) term.out(none);
  for (const auto& line : lines) term.out(line + "\n");
}

// /wakes and /wakes off.
void wake_command(Term& term, WakeHub* hub, bool cancel) {
  if (!hub) term.out("wakes are off (--no-wake)\n");
  else if (cancel) term.out("cancelled " + std::to_string(hub->cancel_all()) + " wake rules\n");
  else print_all(term, hub->list(), "no wake rules\n");
}

void list_processes(Term& term, Processes& processes) {
  auto lines = processes.list();
  for (auto& line : lines) line = visible(line);
  print_all(term, lines, "no processes running\n");
}

// /stop <id>, then what is left.
void stop_process(Term& term, Processes& processes, const std::string& input) {
  const auto id = as_number(trimmed(input.substr(5)));
  if (!id || *id == 0 || *id > static_cast<size_t>(std::numeric_limits<int>::max())) {
    term.styled(ansi::yellow, "usage: /stop <id> (see /ps)\n");
    return;
  }
  if (!processes.stop(static_cast<int>(*id)))
    term.styled(ansi::yellow, "no such process\n");
  list_processes(term, processes);
}

void print_usage(Term& term, const Usage& u, int64_t context, const std::string& cost) {
  const std::pair<const char*, int64_t> counts[] = {{"input ", u.input},
                                                    {" · cache read ", u.cache_read},
                                                    {" · cache write ", u.cache_write},
                                                    {" · output ", u.output},
                                                    {" · context ", context}};
  std::string line;
  for (const auto& [name, count] : counts) line += name + fmt_tokens(count);
  term.out(line + (cost.empty() ? "" : " · cost " + cost) + "\n");
}

// Sends what was typed, or woke the agent, to the model, with messages typed meanwhile held by the composer.
template <typename Turn>
void composed_turn(Term& term, Composer& composer, Turn&& turn) {
  composer.open();
  const std::string stop = turn();
  composer.close();
  if (stop != "end_turn") composer.stopped();
  term.out("\n");
}

// Runs the turn for wake rules that have fired, unless too many have run without the user.
void woken_turn(Repl& repl, Composer& composer, WakeHub& hub) {
  Term& term = repl.term();
  term.out("\n");
  if (!hub.may_wake()) {
    term.styled(ansi::yellow, "wake rules fired, but " + std::to_string(repl.agent().config().max_wakes) +
                                  " woken turns ran in a row: they wait for your next message\n");
    return;
  }
  const std::string note = hub.take_fired();
  if (note.empty()) return;
  const size_t end = note.find('\n');
  term.styled(ansi::dim, "↻ woken: " + visible(note.substr(2, end - 2)) + (end == std::string::npos ? "" : " (and more)") + "\n");
  hub.woke();
  composed_turn(term, composer, [&] { return repl.run_woken_turn(note); });
}

// The next prompt: one that came with a command, one typed during the last turn, or one asked for now.
ReadResult next_input(Repl& repl, Composer& composer, WakeHub* hub, std::string& input) {
  Term& term = repl.term();
  ReadResult r = ReadResult::Line;
  if (input = repl.setup_command().empty() ? repl.take_message() : ""; !input.empty()) {
    term.prompt(input);
  } else if (composer.next(input) || composer.finish_draft(input, r)) {
    if (!input.empty() && r == ReadResult::Line) term.prompt(input);
  } else {
    IdleWait idle;
    if (hub) {
      idle.fd = hub->fd();
      idle.timeout = [hub] { return hub->timeout_ms(); };
      idle.ready = [hub] { return hub->has_fired() && (hub->may_wake() || hub->just_paused()); };
    }
    if (!composer.prompt(input, r, hub ? &idle : nullptr)) {  // which shows its own "›"
      term.styled(ansi::bold, "›");
      term.out(" ");
      r = read_prompt(input, term, hub ? &idle : nullptr);
    }
  }
  return r;
}

// Every command, to choose from.
Choices command_choices() {
  Choices choices{"Choose a command"};
  for (const auto& command : session_commands())
    // Menu actions run in a callback; only the input loop can exit the session.
    if (command.name != "/exit") choices.items.push_back({syntax(command), command.about, command.name});
  return choices;
}

// Runs a command the user didn't type, where leaving can't be asked for.
void issue(Repl& repl, const std::string& command) {
  bool quit = false;
  repl.command(command, quit);
}

// One line the user entered: a command, or a prompt for the model. False to leave.
bool take_line(Repl& repl, Composer& composer, TerminalFrontend& fe, std::string input) {
  Term& term = repl.term();
  bool quit = false;
  const bool menu = input == "/" && repl.present_choices;
  if (menu) repl.present_choices(command_choices());
  if (menu || repl.command(input, quit)) {
    if (quit) return false;
    input = repl.take_message();
    if (input.empty()) return true;
    term.prompt(input);
  }
  if (const std::string setup = repl.setup_command(); !setup.empty()) {
    term.styled(ansi::yellow, "not sent: connect a provider and choose a model first\n");
    issue(repl, setup);
    return true;
  }
  fe.turn_started();
  composed_turn(term, composer, [&] { return repl.run_user_turn(input); });
  return true;
}
}  // namespace

std::optional<size_t> as_number(std::string_view text) {
  size_t number = 0;
  const auto [end, err] = std::from_chars(text.data(), text.data() + text.size(), number);
  if (err != std::errc() || end != text.data() + text.size()) return std::nullopt;
  return number;
}

const std::vector<CommandInfo>& session_commands() { return command_list(); }
void add_session_command(CommandInfo command) { command_list().push_back(std::move(command)); }

bool is_command(const std::string& text) {
  const std::string word = text.substr(0, text.find_first_of(" \t\n"));
  if (word == "/quit") return true;
  for (const CommandInfo& c : session_commands())
    if (c.name == word) return true;
  return false;
}

std::string choose_session(const std::vector<SessionInfo>& sessions, Term& term) {
  const size_t n = std::min(sessions.size(), kListed);
  print_sessions(term, sessions, kListed, false);
  if (!can_ask_user()) {
    std::fflush(stdout);
    std::fputs("serane: choosing a conversation needs a terminal; use --session <id>\n", stderr);
    return "";
  }
  for (;;) {
    term.styled(ansi::yellow, "continue which one? [1-" + std::to_string(n) + ", v1 to view one, or Enter to cancel] ");
    std::string ans;
    const ReadResult r = read_line(ans);
    term.mark_line_start();
    if (r != ReadResult::Line || ans.empty()) return "";
    const bool view = ans[0] == 'v';
    const size_t k = as_number(std::string_view(ans).substr(view ? 1 : 0)).value_or(0);
    if (k < 1 || k > n) continue;
    if (!view) return sessions[k - 1].id;
    std::string error;
    if (!print_chat(term, {sessions[k - 1].id}, error)) term.styled(ansi::yellow, visible(error) + "\n");
    term.out("\n");
  }
}

bool open_session(const Open& what, Config& cfg, std::unique_ptr<SessionLog>& log, SavedSession& saved, std::string& error) {
  SessionInfo info;
  if (!find_session(what.id, info, error)) return false;
  if (info.cwd != cfg.cwd) {
    error = "session " + what.id + " is from another folder; run serane from " + info.cwd + " to continue it";
    return false;
  }
  // Another provider may not be able to read the history, and it would also send it to someone new.
  if (!what.provider.empty()) {
    const Provider* p = find_provider(what.provider);
    if (!p || p->id != info.provider) {
      error = "session " + what.id + " uses " + info.provider + ", and can't be continued with " + what.provider +
              "; continue it as it is, then type /handoff " + what.provider;
      return false;
    }
  }
  if (!set_provider(cfg, info.provider, what.model.empty() ? info.model : what.model, error)) return false;
  log = std::make_unique<SessionLog>();
  if (what.fork ? !log->fork(what.id, what.turns, what.ours, saved, error) : !log->open(what.id, saved, error)) return false;
  saved.title = info.title;  // as renamed
  if (what.model.empty()) cfg.model = saved.model;
  cfg.effort = what.effort.empty() ? saved.effort : what.effort;
  return true;
}

Repl::Repl(Term& term, McpManager& mcp, Frontend& fe, std::unique_ptr<Agent> agent)
    : term_(term), mcp_(mcp), fe_(&fe), agent_(std::move(agent)) {
  answer_plugins();
}

Repl::~Repl() { mcp_.serve_plugins({}); }

void Repl::set_frontend(Frontend& fe) {
  fe_ = &fe;
  agent_->set_frontend(&fe);
}

void Repl::warn(const std::string& why) { term_.styled(ansi::yellow, visible(why) + "\n"); }

bool Repl::attach(const Reference& ref, std::string& error) {
  size_t total = ref.text.size();
  for (const auto& a : agent_->attachments()) total += a.text.size();
  if (total > kMaxReferences) {
    error = "that's too much to attach to one message; choose fewer turns, such as <chat>:2-5";
    return false;
  }
  term_.styled(ansi::dim, "attached " + ref.label + " (about " + fmt_tokens(static_cast<int64_t>(ref.text.size() / 4)) + " tokens)\n");
  if (!ref.left_out.empty()) term_.styled(ansi::yellow, "  turns " + ref.left_out + " don't fit; you can attach them separately\n");
  if (const std::string& now = agent_->config().provider; ref.provider != now)
    term_.styled(ansi::yellow, "  it was with " + ref.provider + ", and will be sent to " + now + "\n");
  agent_->attach(ref.label, ref.text);
  return true;
}

void Repl::print_start() {
  const Config& cfg = agent_->config();
  term_.styled(ansi::bold, "Serane");
  term_.styled(ansi::dim, (cfg.provider.empty() ? "" : " · " + cfg.provider + " · " + cfg.model) + " · " + cfg.cwd + "\n");
  if (cfg.team) term_.styled(ansi::dim, "team mode: the model can delegate to roles in team.json (/team lists them)\n");
  if (cfg.provider == "chatgpt") term_.styled(ansi::dim, "Using ChatGPT plan · manage usage: https://chatgpt.com/settings/usage\n");
}

void Repl::print_continuing(const std::string& title, const std::string& forked_from) {
  term_.styled(ansi::dim, (forked_from.empty() ? "Continuing " : "Forked " + forked_from + " as ") + agent_->session_id() + ": ");
  term_.out(title + "\n");
  if (!forked_from.empty()) term_.styled(ansi::dim, "The original is unchanged. Files weren't changed back.\n");
  const std::string reply = tail_of(agent_->last_reply());
  if (!reply.empty()) term_.out("\n"), term_.reply(reply);
  term_.ensure_newline();
  term_.out("\n");
}

void Repl::continue_with(const Open& next) {
  // Nothing happens to the current conversation unless this works.
  Config next_cfg = agent_->config();
  std::unique_ptr<SessionLog> next_log;
  SavedSession next_saved;
  std::string error;
  if (!open_session(next, next_cfg, next_log, next_saved, error)) return warn(error);
  if (!agent_->attachments().empty()) warn("the chats you attached weren't sent; attach them again here");
  agent_->clear();  // stops its processes and closes its file
  auto next_agent = std::make_unique<Agent>(next_cfg, fe_, &mcp_, &g_cancel);
  next_agent->add_usage(*agent_);
  set_agent(std::move(next_agent));
  const std::string next_title = next_saved.title;
  agent_->resume(std::move(next_log), std::move(next_saved), next.fork);
  print_start();
  print_continuing(next_title, next.fork ? next.id : "");
}

// Commands about saved conversations; false for any other input.
bool Repl::history_command(const std::string& input) {
  const size_t space = input.find_first_of(" \t");
  const std::string name = input.substr(0, space);
  if (!any_of_names(name, {"/history", "/show", "/resume", "/fork", "/rename", "/attach", "/detach"})) return false;
  const std::string arg = trimmed(space == std::string::npos ? "" : input.substr(space), " \t");
  if (name == "/rename") {
    std::string error;
    const std::string id = agent_->session_id();
    if (id.empty())
      warn(agent_->config().save ? "nothing to rename yet: send a message first" : "this conversation isn't saved");
    else if (arg.empty()) warn("use /rename <title>");
    else if (!rename_session(id, arg, error)) warn(error);
    else term_.out("renamed\n");
    return true;
  }
  if (arg.find_first_of(" \t\n") != std::string::npos) warn(name + " takes one thing at most (see /help)");
  else if (name == "/history") list_history(arg);
  else if (name == "/show") show_chat(arg);
  else if (name == "/resume" || name == "/fork") reopen_command(name == "/fork", arg);
  else if (name == "/attach") attach_command(arg);
  else if (arg.empty()) detach_all();
  else warn("usage: /detach");
  return true;
}

void Repl::list_history(const std::string& arg) {
  if (!arg.empty() && arg != "all" && arg != "--all") return warn("use /history or /history --all");
  const bool everywhere = !arg.empty();
  shown_ = list_sessions(everywhere ? "" : agent_->config().cwd);
  if (shown_.empty()) term_.out("no saved conversations\n");
  else if (present_choices) return present_choices(session_choices("Choose a conversation to view", shown_, "/show"));
  shown_ = numbered(term_, std::move(shown_), everywhere);
}

void Repl::show_chat(const std::string& arg) {
  const std::string current = agent_->session_id();
  if (arg.empty() && current.empty()) return warn("this conversation isn't saved");
  ChatRef ref{current};
  std::string error;
  if ((!arg.empty() && !parse_chat_ref(arg, shown_, ref, error)) || !print_chat(term_, ref, error)) warn(error);
}

// /resume and /fork: both carry on in a saved conversation.
void Repl::reopen_command(bool fork, const std::string& arg) {
  if (!agent_->config().save) return warn("--no-save is on, so there's nowhere to save it; start serane without it");
  if (fork) return fork_here(arg);
  ChatRef ref;
  std::string error;
  if (arg.empty()) {
    ref.id = pick_to_resume();
    if (ref.id.empty()) return;
  } else if (!parse_chat_ref(arg, shown_, ref, error)) {
    return warn(error);
  }
  if (ref.first) return warn("/resume continues a whole conversation; use /fork after it to keep only its first turns");
  if (ref.id == agent_->session_id()) return warn("you're already in that conversation");
  Open next;
  next.id = ref.id;
  continue_with(next);
}

void Repl::fork_here(const std::string& arg) {
  Open next;
  next.id = agent_->session_id();
  next.fork = next.ours = true;
  if (!arg.empty()) {
    next.turns = as_number(arg).value_or(0);
    if (next.turns < 1) return warn("/fork takes how many turns to keep; /show numbers them");
  }
  if (next.id.empty()) return warn("there's nothing to fork: this conversation isn't saved");
  next.model = agent_->config().model;
  next.effort = agent_->config().effort;
  continue_with(next);
}

// The id the user picks now. "" if they pick later, pick nothing or there is nothing to pick.
std::string Repl::pick_to_resume() {
  const auto sessions = list_sessions(agent_->config().cwd);
  if (sessions.empty()) {
    term_.out("no saved conversations\n");
  } else if (present_choices) {
    present_choices(session_choices("Choose a conversation to resume", sessions, "/resume"));
  } else if (!may_pick || !can_ask_user()) {
    shown_ = numbered(term_, sessions, false);
    term_.styled(ansi::dim, "/resume <number> continues one\n");
  } else {
    return choose_session(sessions, term_);
  }
  return "";
}

void Repl::attach_command(const std::string& arg) {
  const std::string current = agent_->session_id();
  if (arg.empty() && present_choices) {
    Choices choices = session_choices("Choose a conversation to attach", list_sessions(agent_->config().cwd), "/attach", current);
    if (choices.items.empty()) term_.out("no other saved conversations to attach\n");
    else present_choices(std::move(choices));
    return;
  }
  if (arg.empty()) {
    if (agent_->attachments().empty()) term_.out("nothing is attached; use /attach <chat> (/history lists them)\n");
    for (const auto& a : agent_->attachments()) term_.out("attached " + a.label + "\n");
    return;
  }
  ChatRef ref;
  Reference reference;
  std::string error;
  if (!parse_chat_ref(arg, shown_, ref, error)) warn(error);
  else if (ref.id == current) warn("that's this conversation");
  else if (!make_reference(ref, reference, error) || !attach(reference, error)) warn(error);
}

void Repl::detach_all() {
  if (agent_->attachments().empty()) return term_.out("nothing is attached\n");
  agent_->attachments().clear();
  term_.out("nothing will be attached to your next message\n");
}

void Repl::allow_resume(std::string program) {
  status_.set_resume([this, program = std::move(program)]() -> ResumeCommand {
    const std::string id = agent_->session_id();
    if (id.empty()) return {};
    // Rex only runs a command of the form its rule gives (README.md, "In Rex") and adds serane's start options itself.
    // Never sudo: nobody is asked about what the terminal starts.
    const ApprovalMode mode = agent_->config().approvals;
    return {{program, "--session", id, "--approvals", approval_mode_name(mode == ApprovalMode::Sudo ? ApprovalMode::Auto : mode)},
            agent_->config().cwd};
  });
}

std::string Repl::run_turn(const std::function<std::string()>& turn) {
  status_.turn_started();
  const std::string stop = turn();
  status_.turn_ended(stop, agent_->last_reply());
  return stop;
}

std::string Repl::run_user_turn(const std::string& input) {
  return run_turn([&] { return agent_->run_user_turn(input); });
}

std::string Repl::run_woken_turn(const std::string& note) {
  return run_turn([&] { return agent_->run_woken_turn(note); });
}

bool Repl::command(const std::string& input, bool& quit) {
  const bool ran = run_command(input, quit);
  if (ran && !quit) status_.saved();  // it may have opened another conversation
  return ran;
}

bool Repl::run_command(const std::string& input, bool& quit) {
  const size_t split = input.find_first_of(" \t\r\n");
  const std::string name = input.substr(0, split);
  if (!is_command(name)) {
    // A mistyped command is not a prompt worth a request. A path or a sentence still goes to the model.
    const bool word = name.size() > 1 && name[0] == '/' && name.find_first_not_of("abcdefghijklmnopqrstuvwxyz-", 1) == name.npos;
    std::error_code ec;
    if (!word || name != trimmed(input) || std::filesystem::exists(name, ec)) return false;
    return warn("unknown command " + name + " · /help lists commands"), true;
  }
  const std::string args = split == input.npos ? "" : trimmed(input.substr(split));
  const std::string line = args.empty() ? name : name + " " + args;
  quit = line == "/exit" || line == "/quit";
  if (quit) return true;
  if (line == "/help") {
    term_.out("Session commands:\n");
    size_t column = 0;  // one line each, so the whole list fits on a screen
    for (const auto& cmd : session_commands())
      if (syntax(cmd).size() <= 30) column = std::max(column, syntax(cmd).size());
    for (const auto& cmd : session_commands()) {
      const std::string left = visible(syntax(cmd));
      const bool fits = left.size() <= column;
      term_.out("  " + left + (fits ? std::string(column - left.size() + 2, ' ') : "\n" + std::string(column + 4, ' ')) +
                visible(cmd.about) + "\n");
    }
    return true;
  }
  if (session_command(line) || history_command(line) || settings_command(line) || model_command(line) ||
      handoff_command(line) || team_command(line, *this) || update_command(line, term_) || undo_commands(line) ||
      plugin_command(input)) return true;
  // A malformed local command must not become a model prompt.
  for (const auto& cmd : session_commands())
    if (cmd.name == name) return warn("usage: " + syntax(cmd)), true;
  warn("usage: /exit");  // /quit is an alias.
  return true;
}

// The commands about this session's agent and what runs beside it.
bool Repl::session_command(const std::string& input) {
  if (input == "/stop" || input.rfind("/stop ", 0) == 0) {
    stop_process(term_, agent_->processes(), input);
    return true;
  }
  if (input == "/permissions" || input.starts_with("/permissions ") || (input.starts_with("/mcp ") && input != "/mcp list")) {
    for (const std::string& line : permissions_command(agent_->config().cwd, input)) term_.out(line + "\n");
    return true;
  }
  // These are the whole line.
  static constexpr std::pair<std::string_view, void (*)(Repl&)> kBare[] = {
      {"/wakes", [](Repl& r) { wake_command(r.term_, r.agent_->wakes(), false); }},
      {"/wakes off", [](Repl& r) { wake_command(r.term_, r.agent_->wakes(), true); }},
      {"/clear",
       [](Repl& r) {
         if (WakeHub* hub = r.agent_->wakes()) hub->cancel_all();
         r.agent_->clear();
         r.term_.out("conversation cleared\n");
       }},
      {"/compact",
       [](Repl& r) {
         if (r.agent_->compact()) r.term_.styled(ansi::dim, "conversation compacted into a summary\n");
       }},
      {"/ps", [](Repl& r) { list_processes(r.term_, r.agent_->processes()); }},
      {"/mcp",
       [](Repl& r) {
         print_all(r.term_, r.mcp_.status_lines(), "no MCP servers configured\n");
         for (const std::string& line : trusted_server_lines(r.agent_->config().cwd)) r.term_.out(line + "\n");
       }},
      {"/plugins", [](Repl& r) { print_plugins(r.term_, r.agent_->config().plugins.get()); }},
      {"/skills", [](Repl& r) { print_skills(r.term_, r.agent_->config().plugins.get()); }},
      {"/usage", [](Repl& r) { print_usage(r.term_, r.agent_->totals(), r.agent_->context_tokens(), r.agent_->cost_note()); }},
  };
  for (const auto& [line, run] : kBare)
    if (input == line || (line == "/mcp" && input == "/mcp list")) {
      run(*this);
      return true;
    }
  return false;
}

bool Repl::undo_commands(const std::string& input) {
  const std::string word = input.substr(0, input.find_first_of(" \t"));
  if (word != "/undo" && word != "/redo" && word != "/restore") return false;
  if (input == "/restore" && present_choices && restore_choices()) return true;
  std::string note;
  // The command itself is the confirmation where the terminal can't ask.
  undo_command(term_, agent_->undo(), word.substr(1), trimmed(input.substr(word.size()), " \t"), can_ask_user(), note);
  if (!note.empty()) agent_->add_note(note);
  return true;
}

void Repl::finish(const std::vector<std::string>& unsent) {
  for (const std::string& m : unsent) warn("not sent: " + m);
  if (WakeHub* hub = agent_->wakes(); hub && !hub->empty())
    warn("wake rules end with this session: " + std::to_string(hub->list().size()) + " cancelled");
  if (const std::string id = agent_->session_id(); !id.empty())
    term_.styled(ansi::dim, "To continue this conversation: serane --session " + id + "\n");
}

void run_text(Repl& repl, TerminalFrontend& fe) {
  Term& term = repl.term();
  if (can_ask_user()) repl.present_choices = [&](Choices choices) {
    const std::string selected = choose_in_terminal(term, choices);
    if (!selected.empty()) issue(repl, selected);
  };
  TerminalDialog dialog(term, &repl.status());
  if (can_ask_user()) repl.dialog = &dialog;
  if (const std::string setup = repl.setup_command(); !setup.empty()) issue(repl, setup);
  Composer composer(term, is_command);
  fe.set_composer(&composer);
  if (const Config& cfg = repl.agent().config(); cfg.save)
    composer.keep_in(expand_home("~/.serane/drafts/") + hex_encode(sha256(cfg.cwd)).substr(0, 32));
  // The terminal keeps what is typed until Enter, so connect while the first prompt is being written.
  if (can_ask_user() && repl.setup_command().empty()) repl.agent().expect_prompt();
  Updater updater;
  std::string told;
  if (can_ask_user()) updater.check();
  repl.status().waiting();
  for (;;) {
    print_update_notice(updater.state(), told, term);
    // Looked up each time: /resume, /fork and /handoff replace the agent, and its rules with it.
    WakeHub* hub = repl.agent().wakes();
    std::string input;
    const ReadResult r = next_input(repl, composer, hub, input);
    if (r == ReadResult::Woken) {
      woken_turn(repl, composer, *hub);
      continue;
    }
    if (r == ReadResult::Eof) {
      term.out("\n");
      break;
    }
    if (r == ReadResult::Interrupted) term.out("\n");
    else if (input.find_first_not_of(" \t\r\n") != std::string::npos && !take_line(repl, composer, fe, std::move(input))) break;
  }
  std::vector<std::string> unsent;
  for (std::string m; composer.next(m);) unsent.push_back(m);
  fe.set_composer(nullptr);
  repl.present_choices = {};
  repl.dialog = nullptr;
  repl.status().closed();
  repl.finish(unsent);
}

}  // namespace ax
