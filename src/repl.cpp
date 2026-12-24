#include "repl.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>

#include "composer.hpp"
#include "plugin_cli.hpp"
#include "plugins.hpp"
#include "process.hpp"
#include "provider.hpp"
#include "team_cli.hpp"
#include "undo.hpp"
#include "update_cli.hpp"
#include "wakes.hpp"

namespace ax {

namespace {
std::string trimmed(std::string s) {
  s.erase(0, std::min(s.size(), s.find_first_not_of(" \t")));
  s.erase(s.find_last_not_of(" \t") + 1);
  return s;
}
}  // namespace

namespace {
std::vector<CommandInfo>& command_list() {
  static std::vector<CommandInfo> c = {
      {"/undo", "undo the file changes of the last turn"},
      {"/redo", "take the last /undo back"},
      {"/restore", "list saved states of the files, or go back to one"},
      {"/history", "saved conversations from this folder (all: from everywhere)"},
      {"/resume", "switch to another conversation"},
      {"/fork", "a copy of this conversation, or of its first n turns"},
      {"/handoff", "carry on with another provider: /handoff [provider[:model]] [message]"},
      {"/show", "this conversation, or another one, with turns numbered"},
      {"/attach", "give the model a past conversation with your next message"},
      {"/detach", "take back what /attach added"},
      {"/compact", "summarize the conversation now"},
      {"/clear", "start a new conversation"},
      {"/usage", "tokens used in this session"},
      {"/model", "switch models, of any connected provider: /model [number, id or provider:id]"},
      {"/login", "connect a provider: sign in or add its API key"},
      {"/logout", "disconnect a provider"},
      {"/effort", "show or change reasoning: /effort [level]"},
      {"/approvals", "what runs without asking: /approvals [ask, auto or yolo]"},
      {"/ps", "the processes the model started"},
      {"/stop", "stop a process: /stop <id>"},
      {"/mcp", "MCP servers and their state"},
      {"/plugins", "the plugins in use, and what they add"},
      {"/wakes", "wake rules (off: cancel them all)"},
      {"/team", "set up your team of agents, and turn it on or off"},
      {"/update", "install the latest version of pikachu"},
  };
  return c;
}
}  // namespace

const std::vector<CommandInfo>& session_commands() { return command_list(); }
void add_session_command(CommandInfo command) { command_list().push_back(std::move(command)); }

bool is_command(const std::string& text) {
  const std::string word = text.substr(0, text.find_first_of(" \t\n"));
  if (word == "/exit" || word == "/quit") return true;
  for (const CommandInfo& c : session_commands())
    if (c.name == word) return true;
  return false;
}

std::string choose_session(const std::vector<SessionInfo>& sessions, Term& term) {
  const size_t n = std::min(sessions.size(), kListed);
  print_sessions(term, sessions, kListed, false);
  if (!can_ask_user()) {
    std::fflush(stdout);
    std::fputs("pikachu: choosing a conversation needs a terminal; use --session <id>\n", stderr);
    return "";
  }
  for (;;) {
    term.styled(ansi::yellow, "continue which one? [1-" + std::to_string(n) + ", v1 to view one, or Enter to cancel] ");
    std::string ans;
    const ReadResult r = read_line(ans);
    term.mark_line_start();
    if (r != ReadResult::Line || ans.empty()) return "";
    const bool view = ans[0] == 'v';
    size_t k = 0;
    auto [end, err] = std::from_chars(ans.data() + (view ? 1 : 0), ans.data() + ans.size(), k);
    if (err != std::errc() || end != ans.data() + ans.size() || k < 1 || k > n) continue;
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
    error = "session " + what.id + " is from another folder; run pikachu from " + info.cwd + " to continue it";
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
  if (what.model.empty()) cfg.model = saved.model;
  cfg.effort = what.effort.empty() ? saved.effort : what.effort;
  return true;
}

Repl::Repl(Term& term, McpManager& mcp, Frontend& fe, std::unique_ptr<Agent> agent)
    : term_(term), mcp_(mcp), fe_(&fe), agent_(std::move(agent)) {}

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
  term_.styled(ansi::bold, "Pikachu");
  term_.styled(ansi::dim, (cfg.provider.empty() ? "" : " · " + cfg.provider + " · " + cfg.model) + " · " + cfg.cwd + "\n");
  if (cfg.team) term_.styled(ansi::dim, "team mode: the model can delegate to roles in team.json (/team lists them)\n");
  if (cfg.provider == "chatgpt") term_.styled(ansi::dim, "Using ChatGPT plan · manage usage: https://chatgpt.com/settings/usage\n");
}

void Repl::print_continuing(const std::string& title, const std::string& forked_from) {
  term_.styled(ansi::dim, (forked_from.empty() ? "Continuing " : "Forked " + forked_from + " as ") + agent_->session_id() + ": ");
  term_.out(title + "\n");
  if (!forked_from.empty()) term_.styled(ansi::dim, "The original is unchanged. Files weren't changed back.\n");
  std::string reply = agent_->last_reply();
  constexpr size_t kShown = 1500;
  if (reply.size() > kShown) {
    size_t cut = reply.size() - kShown;
    while (cut < reply.size() && (static_cast<unsigned char>(reply[cut]) & 0xC0) == 0x80) ++cut;
    reply = "…" + reply.substr(cut);
  }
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
  const Usage used = agent_->totals();
  agent_->clear();  // stops its processes and closes its file
  agent_ = std::make_unique<Agent>(next_cfg, fe_, &mcp_, &g_cancel);
  agent_->add_usage(used);
  const std::string next_title = next_saved.title;
  agent_->resume(std::move(next_log), std::move(next_saved), next.fork);
  print_start();
  print_continuing(next_title, next.fork ? next.id : "");
}

// The commands for saved conversations. Returns false if it's something else.
bool Repl::history_command(const std::string& input) {
  const size_t space = input.find_first_of(" \t");
  const std::string name = input.substr(0, space);
  const std::string arg = trimmed(space == std::string::npos ? "" : input.substr(space));
  if (name != "/history" && name != "/show" && name != "/resume" && name != "/fork" && name != "/attach" && name != "/detach")
    return false;
  const std::string current = agent_->session_id();
  std::string error;
  if (arg.find_first_of(" \t\n") != std::string::npos) {
    warn(name + " takes one thing at most (see pikachu --help)");
  } else if (name == "/history") {
    if (!arg.empty() && arg != "all") {
      warn("use /history or /history all");
      return true;
    }
    shown_ = list_sessions(arg == "all" ? "" : agent_->config().cwd);
    if (shown_.empty()) term_.out("no saved conversations\n");
    if (present_choices && !shown_.empty()) {
      Choices choices{"Choose a conversation to view"};
      for (const auto& session : shown_)
        choices.items.push_back({session.title.empty() ? session.id : session.title, session.provider + " · " + session.model,
                                 "/show " + session.id});
      present_choices(std::move(choices));
      return true;
    }
    print_sessions(term_, shown_, kListed, arg == "all");
    shown_.resize(std::min(shown_.size(), kListed));
  } else if (name == "/show") {
    ChatRef ref{current};
    if (arg.empty() && current.empty()) warn("this conversation isn't saved");
    else if ((!arg.empty() && !parse_chat_ref(arg, shown_, ref, error)) || !print_chat(term_, ref, error)) warn(error);
  } else if (name == "/resume" || name == "/fork") {
    Open next;
    if (!agent_->config().save) {
      warn("--no-save is on, so there's nowhere to save it; start pikachu without it");
      return true;
    }
    if (name == "/fork") {
      next.id = current;
      next.fork = next.ours = true;
      auto [end, err] = std::from_chars(arg.data(), arg.data() + arg.size(), next.turns);
      if (!arg.empty() && (err != std::errc() || end != arg.data() + arg.size() || next.turns < 1)) {
        warn("/fork takes how many turns to keep; /show numbers them");
      } else if (current.empty()) {
        warn("there's nothing to fork: this conversation isn't saved");
      } else {
        next.model = agent_->config().model;
        next.effort = agent_->config().effort;
        continue_with(next);
      }
      return true;
    }
    ChatRef ref;
    if (arg.empty()) {
      const auto sessions = list_sessions(agent_->config().cwd);
      if (sessions.empty()) {
        term_.out("no saved conversations\n");
        return true;
      }
      if (present_choices) {
        Choices choices{"Choose a conversation to resume"};
        for (const auto& session : sessions)
          choices.items.push_back({session.title.empty() ? session.id : session.title, session.provider + " · " + session.model,
                                   "/resume " + session.id});
        present_choices(std::move(choices));
        return true;
      }
      if (!may_pick || !can_ask_user()) {
        shown_ = sessions;
        print_sessions(term_, shown_, kListed, false);
        shown_.resize(std::min(shown_.size(), kListed));
        term_.styled(ansi::dim, "/resume <number> continues one\n");
        return true;
      }
      ref.id = choose_session(sessions, term_);
      if (ref.id.empty()) return true;
    } else if (!parse_chat_ref(arg, shown_, ref, error)) {
      warn(error);
      return true;
    }
    if (ref.first) {
      warn("/resume continues a whole conversation; use /fork after it to keep only its first turns");
    } else if (ref.id == current) {
      warn("you're already in that conversation");
    } else {
      next.id = ref.id;
      continue_with(next);
    }
  } else if (name == "/attach") {
    ChatRef ref;
    Reference reference;
    if (arg.empty() && present_choices) {
      Choices choices{"Choose a conversation to attach"};
      for (const auto& session : list_sessions(agent_->config().cwd))
        if (session.id != current)
          choices.items.push_back({session.title.empty() ? session.id : session.title, session.provider + " · " + session.model,
                                   "/attach " + session.id});
      if (choices.items.empty()) term_.out("no other saved conversations to attach\n");
      else present_choices(std::move(choices));
    } else if (arg.empty()) {
      if (agent_->attachments().empty()) term_.out("nothing is attached; use /attach <chat> (/history lists them)\n");
      for (const auto& a : agent_->attachments()) term_.out("attached " + a.label + "\n");
    } else if (!parse_chat_ref(arg, shown_, ref, error)) {
      warn(error);
    } else if (ref.id == current) {
      warn("that's this conversation");
    } else if (!make_reference(ref, reference, error) || !attach(reference, error)) {
      warn(error);
    }
  } else if (agent_->attachments().empty()) {
    term_.out("nothing is attached\n");
  } else {
    agent_->attachments().clear();
    term_.out("nothing will be attached to your next message\n");
  }
  return true;
}

void Repl::allow_resume(std::string program) {
  status_.set_resume([this, program = std::move(program)]() -> ResumeCommand {
    const std::string id = agent_->session_id();
    if (id.empty()) return {};
    // Always these words: Rex only runs a command that has the form its rule gives (README.md, "In Rex"), and adds
    // the options pikachu was started with itself. Never yolo, since nobody asks for what the terminal starts.
    const ApprovalMode mode = agent_->config().approvals;
    return {{program, "--session", id, "--approvals", approval_mode_name(mode == ApprovalMode::Yolo ? ApprovalMode::Auto : mode)},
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
  quit = false;
  if (input == "/exit" || input == "/quit") return quit = true;
  WakeHub* hub = agent_->wakes();
  if (input == "/wakes" || input == "/wakes off") {
    if (!hub) term_.out("wakes are off (--no-wake)\n");
    else if (input == "/wakes off") term_.out("cancelled " + std::to_string(hub->cancel_all()) + " wake rules\n");
    else {
      const auto lines = hub->list();
      if (lines.empty()) term_.out("no wake rules\n");
      for (const auto& l : lines) term_.out(l + "\n");
    }
    return true;
  }
  if (input == "/clear") {
    if (hub) hub->cancel_all();
    agent_->clear();
    term_.out("conversation cleared\n");
    return true;
  }
  if (history_command(input)) return true;
  if (settings_command(input)) return true;
  if (model_command(input)) return true;
  if (handoff_command(input)) return true;
  if (team_command(input, *this)) return true;
  if (update_command(input, term_)) return true;
  const std::string word = input.substr(0, input.find_first_of(" \t"));
  if (word == "/undo" || word == "/redo" || word == "/restore") {
    if (input == "/restore" && present_choices && restore_choices()) return true;
    std::string note;
    // The command itself is the confirmation where the terminal can't ask.
    undo_command(term_, agent_->undo(), word.substr(1), trimmed(input.substr(word.size())), can_ask_user(), note);
    if (!note.empty()) agent_->add_note(note);
    return true;
  }
  if (input == "/compact") {
    if (agent_->compact()) term_.styled(ansi::dim, "conversation compacted into a summary\n");
    return true;
  }
  if (input == "/ps" || input.rfind("/stop ", 0) == 0 || input == "/stop") {
    if (input != "/ps" && !agent_->processes().stop(std::atoi(input.c_str() + std::min<size_t>(6, input.size()))))
      term_.styled(ansi::yellow, "no such process\n");
    auto lines = agent_->processes().list();
    if (lines.empty()) term_.out("no processes running\n");
    for (const auto& l : lines) term_.out(visible(l) + "\n");
    return true;
  }
  if (input == "/mcp") {
    auto lines = mcp_.status_lines();
    if (lines.empty()) term_.out("no MCP servers configured\n");
    for (const auto& l : lines) term_.out(l + "\n");
    return true;
  }
  if (input == "/plugins") {
    print_plugins(term_, agent_->config().plugins.get());
    return true;
  }
  if (input == "/usage") {
    const auto& u = agent_->totals();
    term_.out("input " + fmt_tokens(u.input) + " · cache read " + fmt_tokens(u.cache_read) + " · cache write " +
              fmt_tokens(u.cache_write) + " · output " + fmt_tokens(u.output) + " · context " +
              fmt_tokens(agent_->context_tokens()) + "\n");
    return true;
  }
  if (const auto& plugins = agent_->config().plugins)
    if (std::string prompt = plugins->expand(input); !prompt.empty()) {
      message_ = std::move(prompt);
      return true;
    }
  return false;
}

void Repl::finish(const std::vector<std::string>& unsent) {
  for (const std::string& m : unsent) warn("not sent: " + m);
  if (WakeHub* hub = agent_->wakes(); hub && !hub->empty())
    warn("wake rules end with this session: " + std::to_string(hub->list().size()) + " cancelled");
  if (const std::string id = agent_->session_id(); !id.empty())
    term_.styled(ansi::dim, "To continue this conversation: pikachu --session " + id + "\n");
}

void run_text(Repl& repl, TerminalFrontend& fe) {
  Term& term = repl.term();
  if (can_ask_user()) repl.present_choices = [&](Choices choices) {
    const std::string selected = choose_in_terminal(term, choices);
    if (!selected.empty()) {
      bool quit = false;
      repl.command(selected, quit);
    }
  };
  TerminalDialog dialog(term, &repl.status());
  if (can_ask_user()) repl.dialog = &dialog;
  if (const std::string setup = repl.setup_command(); !setup.empty()) {
    bool quit = false;
    repl.command(setup, quit);
  }
  Composer composer(term, is_command);
  fe.set_composer(&composer);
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
    IdleWait idle;
    if (hub) {
      idle.fd = hub->fd();
      idle.timeout = [hub] { return hub->timeout_ms(); };
      idle.ready = [hub] { return hub->has_fired() && (hub->may_wake() || hub->just_paused()); };
    }
    std::string input;
    ReadResult r = ReadResult::Line;
    if (input = repl.setup_command().empty() ? repl.take_message() : ""; !input.empty()) {
      term.prompt(input);
    } else if (composer.next(input) || composer.finish_draft(input, r)) {
      if (!input.empty() && r == ReadResult::Line) term.prompt(input);
    } else {
      term.styled(ansi::bold, "›");
      term.out(" ");
      r = read_prompt(input, term, hub ? &idle : nullptr);
    }
    if (r == ReadResult::Woken) {
      term.out("\n");
      if (!hub->may_wake()) {
        term.styled(ansi::yellow, "wake rules fired, but " + std::to_string(repl.agent().config().max_wakes) +
                                      " woken turns ran in a row: they wait for your next message\n");
        continue;
      }
      const std::string note = hub->take_fired();
      if (note.empty()) continue;
      term.styled(ansi::dim, "↻ woken: " + visible(note.substr(2, note.find('\n') - 2)) +
                                 (note.find('\n') == std::string::npos ? "" : " (and more)") + "\n");
      hub->woke();
      composer.open();
      const std::string stop = repl.run_woken_turn(note);
      composer.close();
      if (stop != "end_turn") composer.stopped();
      term.out("\n");
      continue;
    }
    if (r == ReadResult::Eof) {
      term.out("\n");
      break;
    }
    if (r == ReadResult::Interrupted) {
      term.out("\n");
      continue;
    }
    if (input.find_first_not_of(" \t\r\n") == std::string::npos) continue;
    bool quit = false;
    if (input == "/" && repl.present_choices) {
      Choices choices{"Choose a command"};
      for (const auto& command : session_commands()) choices.items.push_back({command.name, command.about, command.name});
      repl.present_choices(std::move(choices));
      input = repl.take_message();
      if (input.empty()) continue;
      term.prompt(input);
    } else if (repl.command(input, quit)) {
      if (quit) break;
      input = repl.take_message();
      if (input.empty()) continue;
      term.prompt(input);
    }
    if (const std::string setup = repl.setup_command(); !setup.empty()) {
      term.styled(ansi::yellow, "not sent: connect a provider and choose a model first\n");
      repl.command(setup, quit);
      continue;
    }
    fe.turn_started();
    composer.open();
    const std::string stop = repl.run_user_turn(input);
    composer.close();
    if (stop != "end_turn") composer.stopped();
    term.out("\n");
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
