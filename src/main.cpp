#include <curl/curl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "acp.hpp"
#include "agent.hpp"
#include "ask.hpp"
#include "calls.hpp"
#include "chatgpt.hpp"
#include "composer.hpp"
#include "usage_report.hpp"
#include "defaults.hpp"
#include "doctor.hpp"
#include "history.hpp"
#include "login_env.hpp"
#include "mcp.hpp"
#include "permissions.hpp"
#include "plugin_cli.hpp"
#include "plugins.hpp"
#include "process.hpp"
#include "provider.hpp"
#include "relay.hpp"
#include "relay_tunnel.hpp"
#include "repl.hpp"
#include "session.hpp"
#include "ssh.hpp"
#include "team_cli.hpp"
#include "term_ui.hpp"
#include "undo.hpp"
#include "util.hpp"

namespace {

void on_sigint(int) { ax::g_cancel.store(true); }

void usage() {
  std::puts(
      "serane " SERANE_VERSION " - a fast, minimal coding agent\n\n"
      "usage:\n"
      "  serane [options] [prompt]      run a prompt once, or start an interactive session\n"
      "  serane ask [--json] [prompt]   run a prompt once, from the arguments or stdin, for scripts\n"
      "                                  (--json: print one JSON object with the result on stdout)\n"
      "  serane -a <agent> [prompt]     drive another ACP agent (claude, codex, gemini, fx, grok, opencode)\n"
      "  serane ssh [user@]host [prompt]   work on a Linux server, with your keys staying here (see serane ssh --help)\n"
      "  serane login | serane logout       sign in with ChatGPT, to use your ChatGPT plan, or sign out\n"
      "  serane models [-s <provider>]  list a provider's models\n"
      "  serane undo | serane redo          undo the file changes of the last turn, or take that back\n"
      "  serane restore [<id>]          list the saved states of this project's files, or go back to one (-y: don't ask)\n"
      "  serane acp                     run as an ACP agent on stdio (for Zed, the gx app, ...)\n"
      "  serane sessions [--all]        list the conversations saved in this folder, or in all of them\n"
      "  serane sessions <chat>         show one\n"
      "  serane rename <id> <title>     give a saved conversation another title\n"
      "  serane usage                   tokens and cost per day and model, from the usage log\n"
      "  serane agents                  list ACP agents serane can drive\n"
      "  serane plugin add <folder or git URL[#tag]> | list | remove <name>\n"
      "                                  plugins: skills, commands and MCP servers (-y: don't ask)\n"
      "  serane team                    list team-mode roles and the model that fills each\n"
      "  serane mcp                     connect to configured MCP servers and list their tools\n"
      "  serane doctor [--json] [--online] [--strict]\n"
      "                                  check install, providers, config and terminal (offline, read-only)\n\n"
      "options:\n"
      "  -c, --continue        continue the last conversation in this folder\n"
      "  -r, --resume          choose a conversation from this folder to continue\n"
      "      --session <id>    continue this one\n"
      "      --fork            with one of those: continue a copy, and leave the original as it is\n"
      "      --at <n>          with --fork: keep only its first n turns\n"
      "      --attach <chat>   give the model a past conversation as background (can be repeated)\n"
      "                        <chat> is an id, or some of its turns: <id>:3 or <id>:2-5\n"
      "      --no-undo         do not save the project's files, so changes can't be undone\n"
      "      --no-save         do not save the conversation in ~/.serane/sessions\n"
      "  -s, --provider <id>   anthropic | chatgpt (or codex) | openai | vercel | xai (or grok) | opencode |\n"
      "                        opencode-go | deepseek | groq | cerebras | lyber | configured id\n"
      "                        (or $SERANE_PROVIDER)\n"
      "  -a, --agent <id>      use an ACP agent instead\n"
      "  -m, --model <id>      model (or $SERANE_MODEL; the default depends on the provider)\n"
      "  -e, --effort <level>  low | medium | high | xhigh | max (default high), or default to let the\n"
      "                        model choose (for models without reasoning; not for Claude)\n"
      "      --approvals <m>   auto (default: edits, builds and tests run unasked) | ask | read (only\n"
      "                        reads run unasked) | sudo\n"
      "  -y, --sudo            run tools without asking for approval (--approvals sudo)\n"
      "      --team, --no-team team mode: the model can run tasks in parallel child agents, in roles\n"
      "                        set in team.json (or $SERANE_TEAM=on|off; default off)\n"
      "      --websocket, --no-websocket\n"
      "                        send requests over a WebSocket where the provider has one (OpenAI,\n"
      "                        ChatGPT) instead of HTTP (or $SERANE_WEBSOCKET=on|off; default off)\n"
      "  -i, --interactive     keep the session open after the prompt\n"
      "      --max-turns <n>   stop after n model requests per prompt\n"
      "      --no-thinking     do not show the model's thinking summaries\n"
      "      --no-fallback     disable server-side refusal fallbacks\n"
      "      --no-mcp          skip configured MCP servers\n"
      "      --no-compact      disable automatic context compaction\n"
      "      --compact-at <n>  compact at this share of the context window, such as 60%, or this many\n"
      "                        tokens, such as 200000 (or $SERANE_COMPACT_AT; default 50%)\n"
      "      --no-feedback     no syntax checks, change reports or stale-file notes\n"
      "      --no-watch        find changed files with full workspace listings, not a file watcher\n"
      "      --no-web          don't offer web_search and web_fetch, which use Exa (or $SERANE_WEB=off)\n"
      "      --tools <mode>    core (default) or exec: of the built-in tools only exec, apply_patch\n"
      "                        and the tools loader are sent every request (browser/computer, MCP,\n"
      "                        wake and team task tools still are, when enabled); the rest run as\n"
      "                        exec host calls; smaller prefix\n"
      "                        (or $SERANE_TOOLS=core|exec)\n"
      "      --browser         enable isolated Chrome automation (Node 20+ and Chrome)\n"
      "      --computer-use    enable macOS app automation (macOS 14+)\n"
      "      --no-wake         don't let the model be woken by processes, files or timers while you're idle\n"
      "      --max-wakes <n>   woken turns in a row without a message from you (default 5)\n"
      "      --no-instructions do not load AGENTS.md or CLAUDE.md files\n"
      "      --no-plugins      do not load plugins\n"
      "      --no-color        plain output\n"
      "  -h, --help            show this help\n"
      "  -v, --version         print the version\n\n"
      "files:\n"
      "  ~/.serane/models.json           custom providers, API formats, model limits and compatibility\n"
      "  ~/.serane/mcp.json, ./.mcp.json  MCP servers ({\"mcpServers\": {...}}; project files need trust)\n"
      "  ~/.serane/plugins/, ./.serane/plugins/\n"
      "                                   plugins; a project's need your approval whenever they change\n"
      "  ~/.serane/skills/, ~/.agents/skills/, ./.serane/skills/, ./.agents/skills/\n"
      "                                   skills (<name>/SKILL.md); a project's need the folder trusted\n"
      "  AGENTS.md (or CLAUDE.md)         project instructions; ~/.serane/AGENTS.md applies to all projects\n"
      "  ~/.serane/team.json, ./.serane/team.json\n"
      "                                   team-mode roles ({\"enabled\", \"roles\": {name: {provider or agent,\n"
      "                                   model, ...}}}; project files need trust)\n"
      "  ~/.serane/agents.json            extra ACP agents ({\"agents\": {id: {command, args, env}}});\n"
      "                                   ~/.gx/agents.json is read too\n\n"
      "exit status for a single prompt: 0 finished, 130 interrupted, 1 anything else (an API\n"
      "error, a refusal, a denied tool call, or a token or --max-turns limit)\n\n"
      "environment:\n"
      "  ANTHROPIC_API_KEY (or ANTHROPIC_AUTH_TOKEN), OPENAI_API_KEY, AI_GATEWAY_API_KEY (vercel),\n"
      "  XAI_API_KEY, OPENCODE_API_KEY, DEEPSEEK_API_KEY, GROQ_API_KEY, CEREBRAS_API_KEY, LYBER_API_KEY\n"
      "                                   API keys. chatgpt uses `serane login` instead\n"
      "  ANTHROPIC_BASE_URL, OPENAI_BASE_URL, AI_GATEWAY_BASE_URL, XAI_BASE_URL, OPENCODE_BASE_URL\n"
      "                                   other addresses to send requests to\n"
      "  DEEPSEEK_BASE_URL, GROQ_BASE_URL, CEREBRAS_BASE_URL, LYBER_BASE_URL\n"
      "                                   other Chat Completions endpoints\n"
      "  EXA_API_KEY                      for web search beyond Exa's limit without a key (or /login exa)\n"
      "  SERANE_MODELS_FILE                   another path instead of ~/.serane/models.json\n"
      "  SERANE_APPROVALS                     auto | ask | read | sudo: the default for --approvals\n"
      "  SERANE_USAGE_LOG                     where token counts of each request go (default\n"
      "                                   ~/.serane/usage.jsonl; off to turn it off)\n"
      "  SERANE_TOOL_PREVIEWS                 off to disable compact build and MCP previews (default: on)\n"
      "  SERANE_CACHE_RETENTION               short (default), long (Anthropic 1h, OpenAI 12h/24h, at a higher\n"
      "                                   write price) or none\n"
      "  SERANE_CACHE_WARMING                 idle (default): while serane waits for you, refresh Claude's prompt\n"
      "                                   cache before it expires when that pays for itself; off\n"
      "  SERANE_FOLD_RESULTS                  auto (default): older tool results shrink to their first, last and\n"
      "                                   error lines when the prompt cache has expired or it pays; off\n"
      "  SERANE_CONTEXT_WINDOW                the model's context window in tokens (default: from the catalog or\n"
      "                                   models.json, else learned from errors)\n"
      "  SERANE_COMPACT_AT                    when automatic compaction starts: a share of the context window,\n"
      "                                   such as 60%, or a number of tokens (default 50%; 150000 if the\n"
      "                                   window isn't known)\n"
      "  SERANE_NOTIFY                        when serane finishes or needs you while you're elsewhere: on\n"
      "                                   (default: a desktop notification, or a bell), bell or off\n"
      "  SERANE_STATUS                        on or off: tell the terminal what serane is doing (default: in Rex)\n"
      "  SERANE_UPDATE_CHECK                  off: don't look for new versions when a session starts\n"
      "  SERANE_PASS_KEYS                     the API keys above that commands and MCP servers may have, such\n"
      "                                   as OPENAI_API_KEY,XAI_API_KEY (default: none)\n\n"
      "while serane works: Enter queues a message, which the model gets after its current tool calls, or as\n"
      "the next prompt. Ctrl-S sends it now: a reply is interrupted, and a command keeps running in the\n"
      "background. Up takes queued messages back. Ctrl-C stops, and sends nothing.\n\n"
      "interactive commands: /model [id or number]  /effort [level]  /compact  /clear  /usage  /mcp  /permissions  /plugins  /skills  /ps  /stop <id>  /exit\n"
      "  /team [on|off]    list team-mode roles, or turn team mode on or off for new conversations\n"
      "  /history [all]    list saved conversations, numbered; <chat> below can be one of these numbers\n"
      "  /show [<chat>]    show this conversation, or another one, with its turns numbered\n"
      "  /resume [<chat>]  switch to another conversation from this folder\n"
      "  /undo  /redo      undo the file changes of the last turn, or take that back\n"
      "  /restore [<id>]   list the saved states of this project's files, or go back to one\n"
      "  /fork [<n>]       switch to a copy of this conversation, or of its first n turns\n"
      "  /rename <title>   give this conversation another title (serane rename <id> <title> from the shell)\n"
      "  /handoff [<provider>[:<model>]] [<message>]\n"
      "                    carry on with another provider or model, which gets an account of this conversation\n"
      "  /model            switch models, of any connected provider\n"
      "  /login  /logout   connect a provider (sign in, or add its API key), or disconnect one\n"
      "  /team             set up your team of agents: what each one is for and runs on\n"
      "  /attach <chat>    give the model a past conversation with your next message; /detach undoes it\n"
      "  /update           install the latest version of serane");
}

const char* env(const char* k) {
  const char* v = std::getenv(k);
  return (v && *v) ? v : nullptr;
}

// A variable with two values: false, having said so, if it is set to something else.
bool env_choice(const char* name, const std::string& first, const std::string& second, bool& is_first) {
  const char* v = env(name);
  if (!v) return true;
  if (v != first && v != second) {
    std::fprintf(stderr, "serane: %s must be %s or %s\n", name, first.c_str(), second.c_str());
    return false;
  }
  is_first = v == first;
  return true;
}

template <class Number>
bool positive(const char* flag, const std::string& v, Number& out) {
  const auto [end, err] = std::from_chars(v.data(), v.data() + v.size(), out);
  if (err == std::errc() && end == v.data() + v.size() && out >= 1) return true;
  std::fprintf(stderr, "serane: %s needs a positive number\n", flag);
  return false;
}

// For a command that was given a prompt it has no use for.
int refuse_prompt(const std::string& command, const char* what) {
  std::fprintf(stderr, "serane: %s doesn't take %s. To send a prompt that starts with it, use: serane -- %s ...\n",
               command.c_str(), what, command.c_str());
  return 2;
}

// MCP servers from the user's config, the project's if the user trusts it, and plugins'.
std::vector<ax::McpServerConfig> mcp_servers(const std::string& cwd, ax::Term& term, bool may_ask, const ax::PluginSet* plugins) {
  std::vector<std::string> warnings;
  std::vector<ax::McpServerConfig> out;
  for (auto& f : ax::load_mcp_config(cwd, warnings)) {
    const auto changes = f.project && !f.servers.empty() ? ax::server_changes(cwd, f.servers) : std::nullopt;
    if (changes) {
      std::string names;
      for (const auto& s : f.servers) names += (names.empty() ? "" : ", ") + s.name;
      if (!may_ask) {
        const char* why = changes->empty() ? "folder not trusted yet" : "not approved as defined now";
        term.styled(ax::ansi::yellow, "skipping " + f.path + " (" + names + "): " + why + "\n");
        continue;
      }
      term.styled(ax::ansi::yellow, f.path + " wants to start MCP servers: " + names + "\n");
      if (!changes->empty()) term.out("not yet approved as defined now:\n" + *changes);
      if (!ax::ask_yes(term, ax::ansi::dim, "  they run commands on this machine. Trust this folder? [y/N] ")) continue;
      ax::trust_project(cwd);
      ax::trust_servers(cwd, f.servers);
    }
    for (auto& s : f.servers) out.push_back(std::move(s));
  }
  if (plugins)
    for (const ax::Plugin& p : plugins->plugins()) out.insert(out.end(), p.servers.begin(), p.servers.end());
  for (const auto& w : warnings) term.styled(ax::ansi::yellow, "warning: " + w + "\n");
  return out;
}

// ---------------------------------------------------------------- the command line

// What the command line asked for.
struct Invocation {
  ax::Config cfg;
  std::string prompt, agent_id, command, provider, model;
  ax::Open what;
  std::vector<std::string> attach_args, plugin_args;
  bool use_mcp = true, effort_set = false, all = false, at_set = false, compact_at_set = false;
  bool resume_last = false, resume_pick = false, resume_id = false, no_save = false;
  bool stay = false, no_wake = false, no_web = false;
  bool ask = false, json = false;  // `serane ask`, and its --json
  std::optional<bool> team_flag, websocket_flag, exec_tools_flag;

  bool resuming() const { return resume_last || resume_pick || resume_id; }
  void add_to_prompt(const std::string& word) { prompt += (prompt.empty() ? "" : " ") + word; }
};

// An option on its own.
struct Switch {
  const char *brief, *name;  // brief: "" if there is no short form
  void (*set)(Invocation&);
};
const Switch kSwitches[] = {
    {"-c", "--continue", [](Invocation& in) { in.resume_last = true; }},
    {"-r", "--resume", [](Invocation& in) { in.resume_pick = true; }},
    {"", "--fork", [](Invocation& in) { in.what.fork = true; }},
    {"", "--all", [](Invocation& in) { in.all = true; }},
    {"", "--json", [](Invocation& in) { in.json = true; }},
    {"", "--no-save", [](Invocation& in) { in.no_save = true; }},
    {"", "--no-undo", [](Invocation& in) { in.cfg.undo = false; }},
    {"-y", "--sudo", [](Invocation& in) { in.cfg.approvals = ax::ApprovalMode::Sudo; }},
    {"", "--no-web", [](Invocation& in) { in.no_web = true; }},
    {"", "--browser", [](Invocation& in) { in.cfg.browser = true; }},
    {"", "--computer-use", [](Invocation& in) { in.cfg.computer_use = true; }},
    {"", "--no-wake", [](Invocation& in) { in.no_wake = true; }},
    {"-i", "--interactive", [](Invocation& in) { in.stay = true; }},
    {"", "--team", [](Invocation& in) { in.team_flag = true; }},
    {"", "--no-team", [](Invocation& in) { in.team_flag = false; }},
    {"", "--websocket", [](Invocation& in) { in.websocket_flag = true; }},
    {"", "--no-websocket", [](Invocation& in) { in.websocket_flag = false; }},
    {"", "--no-thinking", [](Invocation& in) { in.cfg.show_thinking = false; }},
    {"", "--no-fallback", [](Invocation& in) { in.cfg.fallbacks = false; }},
    {"", "--no-mcp", [](Invocation& in) { in.use_mcp = false; }},
    {"", "--no-plugins", [](Invocation& in) { in.cfg.use_plugins = false; }},
    {"", "--no-compact", [](Invocation& in) { in.cfg.auto_compact = false; }},
    {"", "--no-feedback", [](Invocation& in) { in.cfg.feedback = false; }},
    {"", "--no-watch", [](Invocation& in) { in.cfg.watch = false; }},
    {"", "--no-instructions", [](Invocation& in) { in.cfg.instructions = false; }},
    {"", "--no-color", [](Invocation& in) { in.cfg.color = false; }},
};

// An option followed by its value. False, having said why, if the value won't do.
struct Setting {
  const char *brief, *name;
  bool (*set)(Invocation&, const std::string&);
};
const Setting kSettings[] = {
    {"-a", "--agent", [](Invocation& in, const std::string& v) { in.agent_id = v; return true; }},
    {"-s", "--provider", [](Invocation& in, const std::string& v) { in.provider = v; return true; }},
    {"-m", "--model", [](Invocation& in, const std::string& v) { in.model = v; return true; }},
    {"-e", "--effort", [](Invocation& in, const std::string& v) {
       in.cfg.effort = v;
       return in.effort_set = true;
     }},
    {"", "--session", [](Invocation& in, const std::string& v) {
       in.what.id = v;
       return in.resume_id = true;
     }},
    {"", "--at", [](Invocation& in, const std::string& v) { return in.at_set = positive("--at", v, in.what.turns); }},
    {"", "--attach", [](Invocation& in, const std::string& v) { in.attach_args.push_back(v); return true; }},
    {"", "--approvals", [](Invocation& in, const std::string& v) {
       if (ax::parse_approval_mode(v, in.cfg.approvals)) return true;
       std::fprintf(stderr, "serane: --approvals needs %s\n", ax::approval_mode_names().c_str());
       return false;
     }},
    {"", "--tools", [](Invocation& in, const std::string& v) {
       if (v != "core" && v != "exec") {
         std::fprintf(stderr, "serane: --tools needs core or exec\n");
         return false;
       }
       in.exec_tools_flag = v == "exec";
       return true;
     }},
    {"", "--max-wakes", [](Invocation& in, const std::string& v) { return positive("--max-wakes", v, in.cfg.max_wakes); }},
    {"", "--max-turns", [](Invocation& in, const std::string& v) { return positive("--max-turns", v, in.cfg.max_turns); }},
    {"", "--compact-at", [](Invocation& in, const std::string& v) {
       if (in.cfg.compact_at.parse(v)) return in.compact_at_set = true;
       std::fprintf(stderr, "serane: --compact-at needs a share such as 60%% (1-95%%) or a number of tokens such as 200000\n");
       return false;
     }},
};

template <class Option, size_t N>
const Option* find_option(const Option (&options)[N], const std::string& arg) {
  for (const Option& o : options)
    if (arg == o.name || (*o.brief && arg == o.brief)) return &o;
  return nullptr;
}

// Fills `in` from the arguments. Returns the status to exit with, if there is nothing more to do.
std::optional<int> parse_arguments(int argc, char** argv, Invocation& in) {
  static const std::vector<std::string> commands = {"acp",  "agents", "mcp",     "login",        "logout", "models", "undo",
                                                    "redo", "restore", "undo-cleanup", "team", "plugin", "sessions",
                                                    "rename", "usage"};
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "-h" || a == "--help") {
      usage();
      return 0;
    }
    if (a == "-v" || a == "--version") {
      std::puts("serane " SERANE_VERSION);
      return 0;
    }
    if (const Switch* option = find_option(kSwitches, a)) {
      option->set(in);
    } else if (const Setting* setting = find_option(kSettings, a)) {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "serane: %s needs a value\n", setting->name);
        return 2;
      }
      if (!setting->set(in, argv[++i])) return 2;
    } else if (a.starts_with("--tools=")) {
      if (!find_option(kSettings, "--tools")->set(in, a.substr(8))) return 2;
    } else if (a == "--") {
      for (++i; i < argc; ++i) in.add_to_prompt(argv[i]);
    } else if (!a.empty() && a[0] == '-') {
      std::fprintf(stderr, "serane: unknown option %s (try --help)\n", a.c_str());
      return 2;
    } else if (in.prompt.empty() && in.command.empty() && !in.ask && a == "ask" && in.agent_id.empty()) {
      // After -a, "ask" stays a word of the prompt for that agent.
      in.ask = true;
    } else if (in.prompt.empty() && in.command.empty() && !in.ask &&
               std::find(commands.begin(), commands.end(), a) != commands.end()) {
      in.command = a;
    } else if (in.command == "plugin") {
      in.plugin_args.push_back(a);
    } else {
      in.add_to_prompt(a);
    }
  }
  return std::nullopt;
}

// Options that decide what the environment would otherwise. False for a variable that can't be read.
bool read_switches(Invocation& in) {
  ax::Config& cfg = in.cfg;
  if (in.websocket_flag) cfg.websocket_wanted = *in.websocket_flag;
  else if (!env_choice("SERANE_WEBSOCKET", "on", "off", cfg.websocket_wanted)) return false;
  if (!env_choice("SERANE_WEB", "on", "off", cfg.web)) return false;
  if (in.no_web) cfg.web = false;
  if (in.exec_tools_flag) {
    cfg.exec_tools = *in.exec_tools_flag;
    return true;
  }
  bool core = !cfg.exec_tools;
  if (!env_choice("SERANE_TOOLS", "core", "exec", core)) return false;
  cfg.exec_tools = !core;
  return true;
}

// Why these options can't be used together, or "".
std::string conflict(const Invocation& in) {
  if (in.resume_last + in.resume_pick + in.resume_id + in.no_save > 1)
    return "use only one of --continue, --resume, --session and --no-save";
  if (in.what.fork && !in.resuming()) return "--fork needs one of --continue, --resume and --session";
  if (in.at_set && !in.what.fork) return "--at needs --fork";
  if (in.all && in.command != "sessions") return "--all is only for serane sessions";
  if (in.json && !in.ask) return "--json is only for serane ask";
  if (in.json && !in.agent_id.empty()) return "--json can't be used with --agent";
  if (in.ask && in.stay) return "serane ask runs one prompt, so it can't be used with --interactive";
  if ((in.resuming() || !in.attach_args.empty()) && (!in.agent_id.empty() || !in.command.empty()))
    return "--continue, --resume, --session and --attach can't be used with " +
           (in.agent_id.empty() ? in.command : std::string("--agent"));
  return "";
}

// The settings only the environment has. False, having said why, if one of them can't be read.
bool read_environment(ax::Config& cfg, bool compact_at_set) {
  cfg.cwd = std::filesystem::current_path().string();
  if (!env_choice("SERANE_TOOL_PREVIEWS", "on", "off", cfg.tool_previews)) return false;
  // Token counts of every request, for working out where usage went. SERANE_USAGE_LOG=off turns it off.
  if (const char* v = env("SERANE_USAGE_LOG")) {
    if (std::string(v) != "off") cfg.usage_log = v;
  } else if (const std::string home = ax::expand_home("~/.serane"); !home.empty() && home[0] == '/') {
    mkdir(home.c_str(), 0700);
    cfg.usage_log = home + "/usage.jsonl";
  }
  // The flag wins over the variable.
  if (const char* v = env("SERANE_COMPACT_AT"); v && !compact_at_set && !cfg.compact_at.parse(v)) {
    std::fprintf(stderr, "serane: SERANE_COMPACT_AT must be a share such as 60%% (1-95%%) or a number of tokens such as 200000\n");
    return false;
  }
  // The model's context window, for providers that don't say.
  if (const char* v = env("SERANE_CONTEXT_WINDOW")) {
    char* end = nullptr;
    const long long n = std::strtoll(v, &end, 10);
    if (*end || n < 1000) {
      std::fprintf(stderr, "serane: SERANE_CONTEXT_WINDOW must be a number of tokens, such as 200000\n");
      return false;
    }
    cfg.context_window = n;
  }
  if (const char* v = env("SERANE_CACHE_RETENTION")) {
    cfg.cache_retention = v;
    if (cfg.cache_retention != "short" && cfg.cache_retention != "long" && cfg.cache_retention != "none") {
      std::fprintf(stderr, "serane: SERANE_CACHE_RETENTION must be short, long or none\n");
      return false;
    }
  }
  return env_choice("SERANE_CACHE_WARMING", "idle", "off", cfg.cache_warming) &&
         env_choice("SERANE_FOLD_RESULTS", "auto", "off", cfg.fold_results);
}

// ---------------------------------------------------------------- commands

ax::AskReport report;  // filled in only for `serane ask --json`

int fail(const std::string& why) {
  report.error = why;
  std::fflush(stdout);
  std::fprintf(stderr, "serane: %s\n", ax::visible(why).c_str());
  return 1;
}

void load_plugins(ax::Config& cfg, ax::Term& term, bool may_ask, bool skills = false) {
  cfg.plugins = ax::load_session_plugins(cfg.cwd, term, may_ask, cfg.use_plugins, skills);
}

int sessions_command(const Invocation& in, ax::Term& term) {
  if (in.prompt.empty()) {
    const auto sessions = ax::list_sessions(in.all ? "" : in.cfg.cwd);
    if (sessions.empty())
      term.out(in.all ? "no saved conversations\n" : "no saved conversations from this folder (try --all)\n");
    ax::print_sessions(term, sessions, 0, in.all);
    return 0;
  }
  if (in.all || in.prompt.find(' ') != std::string::npos) {
    std::fprintf(stderr, "serane: use: serane sessions [--all], or serane sessions <chat>. To send a prompt that starts with it, "
                         "use: serane -- sessions ...\n");
    return 2;
  }
  ax::ChatRef ref;
  std::string error;
  if (!ax::parse_chat_ref(in.prompt, ax::list_sessions(in.cfg.cwd), ref, error) || !ax::print_chat(term, ref, error))
    return fail(error);
  return 0;
}

// Started by Undo::tidy().
int undo_cleanup_command(const Invocation& in) {
  std::string error;
  if (ax::Undo(in.cfg.cwd).clean_up(error)) return 0;
  std::fprintf(stderr, "serane: %s\n", ax::visible(error).c_str());
  return 1;
}

int history_command(const Invocation& in, ax::Term& term) {
  if (in.prompt.find(' ') != std::string::npos || (in.command != "restore" && !in.prompt.empty()))
    return refuse_prompt(in.command, "that");
  ax::Undo undo(in.cfg.cwd);
  std::string note;
  const bool ask = in.cfg.approvals != ax::ApprovalMode::Sudo;
  return ax::undo_command(term, undo, in.command, in.prompt, ask, note) ? 0 : 1;
}

int models_command(Invocation& in, ax::Term& term) {
  std::string error;
  std::vector<std::string> models;
  if (!ax::set_provider(in.cfg, in.provider, in.model, error, false) || !ax::list_models(in.cfg, models, error)) {
    std::fprintf(stderr, "serane: %s\n", ax::visible(error).c_str());
    return 1;
  }
  for (const auto& name : models) term.out(ax::visible(name) + "\n");
  return 0;
}

int agents_command(ax::Term& term) {
  for (const auto& a : ax::acp_agents()) {
    const auto* launch = ax::acp_launch(a);
    const std::string found = launch ? ax::which((*launch)[0]) : "";
    term.out(a.id + "  ");
    term.styled(ax::ansi::dim, a.label + "  ");
    if (found.empty()) term.styled(ax::ansi::yellow, "not found — " + a.install_hint + "\n");
    else term.styled(ax::ansi::green, found + "\n");
  }
  return 0;
}

int mcp_command(ax::Config& cfg, ax::Term& term, bool may_ask) {
  load_plugins(cfg, term, may_ask);
  auto servers = mcp_servers(cfg.cwd, term, may_ask, cfg.plugins.get());
  if (servers.empty()) {
    term.out("no MCP servers configured (~/.serane/mcp.json or ./.mcp.json)\n");
    return 0;
  }
  ax::McpManager mcp;
  mcp.start(std::move(servers), cfg.cwd);
  if (!mcp.wait_ready(&ax::g_cancel)) {
    std::fflush(stdout);
    std::_Exit(130);
  }
  for (const auto& l : mcp.status_lines()) term.out(l + "\n");
  for (const auto& d : mcp.tool_definitions()) term.styled(ax::ansi::dim, "  " + d["name"].as_str() + "\n");
  std::fflush(stdout);
  std::_Exit(0);  // skip orderly MCP shutdown; children see EOF
}

int rename_command(const Invocation& in, ax::Term& term) {
  const size_t space = in.prompt.find(' ');
  std::string error;
  if (space == std::string::npos) error = "use: serane rename <id> <title>";
  else if (ax::rename_session(in.prompt.substr(0, space), in.prompt.substr(space + 1), error)) return 0;
  term.styled(ax::ansi::yellow, ax::visible(error) + "\n");
  return 1;
}

// Every command but team, which needs what a session needs.
int run_command(Invocation& in, ax::Term& term, bool may_ask) {
  const std::string& command = in.command;
  if (command == "sessions") return sessions_command(in, term);
  if (command == "rename") return rename_command(in, term);
  if (command == "usage" && in.prompt.empty()) return ax::print_usage_report(in.cfg.usage_log, term);
  if (command == "plugin")
    return ax::plugin_cli(in.plugin_args, in.cfg.cwd, in.cfg.approvals == ax::ApprovalMode::Sudo, term);
  if (command == "undo-cleanup") return undo_cleanup_command(in);
  if (command == "undo" || command == "redo" || command == "restore") return history_command(in, term);
  if (command == "agents") return agents_command(term);
  if (command == "mcp") return mcp_command(in.cfg, term, may_ask);
  if (!in.prompt.empty()) return refuse_prompt(command, "anything else");  // login, logout and models
  if (command == "models") return models_command(in, term);
  return command == "login" ? ax::chatgpt_login() : ax::chatgpt_logout();
}

[[noreturn]] void drive_agent(Invocation& in, ax::Term& term, bool may_ask) {
  ax::stop_processes_on({SIGTERM, SIGHUP});  // and put the terminal back
  load_plugins(in.cfg, term, may_ask);  // that agent can use their MCP servers, but nothing else of them
  if (!ax::hook_servers(in.cfg.plugins.get()).empty())
    term.styled(ax::ansi::yellow, "warning: plugins' hooks don't check what other agents do\n");
  auto servers = in.use_mcp ? mcp_servers(in.cfg.cwd, term, may_ask, in.cfg.plugins.get())
                            : std::vector<ax::McpServerConfig>{};
  const int rc = ax::run_acp_client(in.agent_id, in.cfg, in.prompt, servers);
  std::fflush(stdout);
  std::_Exit(rc);
}

// ---------------------------------------------------------------- sessions

// The past conversations given with --attach. False, with why, if one can't be read or they are too much.
bool read_references(const std::vector<std::string>& args, std::vector<ax::Reference>& references, std::string& error) {
  for (const auto& arg : args) {
    ax::ChatRef ref;
    references.emplace_back();
    if (!ax::parse_chat_ref(arg, {}, ref, error) || !ax::make_reference(ref, references.back(), error)) return false;
  }
  size_t total = 0;
  for (const auto& ref : references) total += ref.text.size();
  if (total <= ax::kMaxReferences) return true;
  error = "that's too much to attach to one message; choose fewer turns, such as <id>:2-5";
  return false;
}

// Picks the conversation to continue and opens it. Returns the status to exit with if that can't be done.
std::optional<int> resume(Invocation& in, ax::Term& term, std::unique_ptr<ax::SessionLog>& log, ax::SavedSession& saved) {
  if (!in.resume_id) {
    const auto sessions = ax::list_sessions(in.cfg.cwd);
    if (sessions.empty()) return fail("there are no saved conversations from this folder");
    in.what.id = in.resume_last ? sessions[0].id : ax::choose_session(sessions, term);
    if (in.what.id.empty()) return 1;
  }
  in.what.provider = in.provider;
  in.what.model = in.model;
  if (in.effort_set) in.what.effort = in.cfg.effort;
  std::string error;
  if (!ax::open_session(in.what, in.cfg, log, saved, error)) return fail(error);
  return std::nullopt;
}

// A session can start without a provider: the user connects one, or chooses between several, in it.
std::optional<int> choose_provider(Invocation& in, ax::Term& term, bool interactive) {
  std::string error;
  if (ax::set_provider(in.cfg, in.provider, in.model, error)) return std::nullopt;
  const char* named = env("SERANE_PROVIDER");
  const std::string wanted = !in.provider.empty() ? in.provider : named ? named : "";
  const ax::Provider* p = ax::find_provider(wanted);
  if (!interactive || !ax::provider_config_error().empty() ||
      (!wanted.empty() && (!p || ax::connection(*p) != ax::Connection::None)))
    return fail(error);
  if (!wanted.empty()) term.styled(ax::ansi::yellow, ax::visible(p->label) + " isn't connected yet\n");
  in.cfg.provider.clear();
  in.cfg.model.clear();
  return std::nullopt;
}

int run_session(Invocation& in, ax::Term& term, bool may_ask, const std::string& resume_token, const char* program) {
  ax::Config& cfg = in.cfg;
  std::string error;
  std::vector<ax::Reference> references;
  if (!read_references(in.attach_args, references, error)) return fail(error);

  // Team mode: the files are only read when the flag or SERANE_TEAM hasn't turned it off.
  ax::TeamConfig team = ax::builtin_team();
  const char* team_env = env("SERANE_TEAM");
  const bool team_off = in.team_flag ? !*in.team_flag : team_env && std::string(team_env) == "off";
  const bool team_command = in.command == "team";
  if ((!team_off || team_command) && !ax::load_team_files(cfg.cwd, term, may_ask, team)) return 1;
  bool team_on = false;
  if (std::string why; !ax::team_enabled(in.team_flag, team, team_on, why)) return fail(why);
  if (team_on && !in.resuming())
    ax::orchestrator_choice(team, in.provider, in.model, cfg.effort, in.effort_set);
  if (team_command) {
    if (!in.prompt.empty()) return fail("serane team doesn't take anything else");
    if (std::string why; !ax::set_provider(cfg, in.provider, in.model, why, false))
      term.styled(ax::ansi::yellow, ax::visible(why) + "\n");
    ax::print_team(term, team, cfg, team_on);
    return 0;
  }

  std::string prompt = in.prompt, first;  // first: the prompt that an interactive session starts with
  if (in.stay && may_ask && isatty(STDOUT_FILENO)) first.swap(prompt);
  const bool interactive = prompt.empty() && may_ask && isatty(STDOUT_FILENO);
  std::unique_ptr<ax::SessionLog> log;
  ax::SavedSession saved;
  cfg.save = !in.no_save;
  if (in.resuming()) {
    if (const auto status = resume(in, term, log, saved)) return *status;
  } else {
    if (const auto status = choose_provider(in, term, interactive)) return *status;
    ax::apply_defaults(cfg, !in.model.empty() || env("SERANE_MODEL"), in.effort_set);
  }
  if (!ax::apply_team(cfg, team, in.team_flag, term, interactive)) return 1;

  ax::stop_processes_on({SIGTERM, SIGHUP});
  load_plugins(cfg, term, may_ask, true);
  if (cfg.plugins) {
    std::string rest;
    if (!interactive && cfg.plugins->answered(prompt, rest))
      return fail("a command that a plugin answers needs an interactive session");
    if (std::string text = cfg.plugins->expand(prompt); !text.empty()) prompt = std::move(text);
  }
  ax::McpManager mcp;
  mcp.start(in.use_mcp ? mcp_servers(cfg.cwd, term, may_ask, cfg.plugins.get()) : ax::hook_servers(cfg.plugins.get()),
            cfg.cwd);  // connects while you type
  cfg.hooks = ax::connect_hooks(cfg.plugins.get(), mcp);
  const std::unique_ptr<ax::TerminalFrontend> frontend =
      in.json ? std::make_unique<ax::AskFrontend>(term, cfg.show_thinking, report)
              : std::make_unique<ax::TerminalFrontend>(term, cfg.show_thinking);
  ax::TerminalFrontend& fe = *frontend;
  cfg.wakes = prompt.empty() && !in.no_wake;  // interactive sessions only: someone sees and approves woken turns
  cfg.leave_running = !prompt.empty();
  cfg.reasoning_summaries = prompt.empty() || isatty(STDOUT_FILENO);  // a script has no use for them
  auto agent = std::make_unique<ax::Agent>(cfg, &fe, &mcp, &ax::g_cancel);
  const std::string title = saved.title;
  if (in.resuming()) agent->resume(std::move(log), std::move(saved), in.what.fork);
  ax::Repl repl(term, mcp, fe, std::move(agent));
  if (isatty(STDOUT_FILENO))
    repl.status().set_host(ax::make_terminal_host(env, resume_token, [&](const std::string& s) { term.control(s); }));
  fe.set_status(&repl.status());
  repl.set_message(first);
  auto attach_all = [&] {
    for (const auto& ref : references)
      if (!repl.attach(ref, error)) term.styled(ax::ansi::yellow, error + "\n");
  };

  int rc = 0;
  if (!prompt.empty()) {
    attach_all();
    rc = ax::exit_code(repl.run_user_turn(prompt));
    report.session_id = repl.agent().session_id();
    report.write(rc);  // here, since this ends in _Exit
    auto& processes = repl.agent().processes();
    if (rc != 130)  // the task may be a server to leave running, but Ctrl-C stops everything
      for (const auto& line : processes.leave_running()) term.styled(ax::ansi::yellow, "left running: " + ax::visible(line) + "\n");
    if (!processes.list().empty()) term.styled(ax::ansi::yellow, "stopping these processes, because serane is exiting\n");
  } else {
    repl.allow_resume(ax::program_to_resume(program, cfg.cwd));
    repl.print_start();
    if (in.resuming()) repl.print_continuing(title, in.what.fork ? in.what.id : "");
    attach_all();
    term.styled(ax::ansi::dim, "Ctrl-C interrupts · /history lists saved chats · /mcp lists MCP servers · /exit or Ctrl-D quits\n\n");
    ax::run_text(repl, fe);
  }
  repl.agent().stop_automation();
  ax::stop_all_processes();
  std::fflush(stdout);
  std::_Exit(rc);  // MCP children get EOF on stdin and exit
}

int start(Invocation& in, const std::string& resume_token, const char* program);

}  // namespace

int main(int argc, char** argv) {
  // Run by commands, so it's kept apart from everything else serane does.
  if (argc > 2 && std::string(argv[1]) == "mcp" && std::string(argv[2]) == "call") return ax::run_mcp_call(argc - 3, argv + 3);

  const std::string resume_token = ax::take_resume_token();
  if (argc > 1 && std::string(argv[1]) == "--relay-protocol") return std::printf("%d\n", ax::kRelayProtocol), 0;
  if (argc == 3 && std::string(argv[1]) == "--relay-bridge") return ax::run_relay_bridge(argv[2]);
  if (argc > 1 && std::string(argv[1]) == "ssh") return ax::run_ssh({argv + 2, argv + argc});
  // Early, before the usage log or curl: doctor is read-only and offline unless --online.
  if (argc > 1 && std::string(argv[1]) == "doctor") return ax::run_doctor({argv + 2, argv + argc});

  Invocation in;
  ax::Config& cfg = in.cfg;
  cfg.color = isatty(STDOUT_FILENO) && !env("NO_COLOR");
  if (const auto status = parse_arguments(argc, argv, in)) return *status;
  if (!in.agent_id.empty() && cfg.max_turns > 0) {
    std::fprintf(stderr, "serane: --max-turns can't be used with --agent\n");
    return 2;
  }
  if (!in.ask || !in.json) return start(in, resume_token, argv[0]);
  report.take_stdout();
  cfg.color = cfg.color && isatty(STDERR_FILENO);
  const int rc = start(in, resume_token, argv[0]);
  report.write(rc);  // a run that ended before the prompt did
  return rc;
}

namespace {

int start(Invocation& in, const std::string& resume_token, const char* program) {
  ax::Config& cfg = in.cfg;
  if (!read_switches(in)) return 2;
  if (const std::string why = conflict(in); !why.empty()) {
    report.error = why;
    std::fprintf(stderr, "serane: %s\n", why.c_str());
    return 2;
  }
  // Read before Ctrl-C is caught, so it still stops a serane that waits for stdin.
  if (in.ask && in.command.empty() && in.prompt.empty()) {
    if (!isatty(STDIN_FILENO)) in.prompt = ax::trimmed(std::string(std::istreambuf_iterator<char>(std::cin), {}));
    if (in.prompt.empty()) {
      report.error = "serane ask needs a prompt, as arguments or on stdin";
      std::fprintf(stderr, "serane: %s\n", report.error.c_str());
      return 2;
    }
  }
  report.ask_nothing_unseen();
  if (in.command == "acp" && in.prompt == "login") {  // how ACP clients start the sign-in that `serane acp` offers
    in.command = "login";
    in.prompt.clear();
  }
  // Before reading any settings, and before any thread starts.
  if (in.command == "acp") {
    if (!ax::load_login_env())
      std::fputs("serane: couldn't load your login shell's environment, so some commands may not be found\n", stderr);
    ax::reload_providers();
  }
  if (!read_environment(cfg, in.compact_at_set)) return 2;
  signal(SIGPIPE, SIG_IGN);
  signal(SIGCHLD, SIG_DFL);  // if our parent ignored it, we would never see exit codes
  curl_global_init(CURL_GLOBAL_DEFAULT);

  if (in.command == "acp") {
    ax::stop_processes_on({SIGTERM, SIGHUP, SIGINT});
    return ax::run_acp_agent(cfg, in.provider, in.model);  // stdout is the protocol from here on
  }

  // No SA_RESTART: a Ctrl-C must interrupt a blocking read at the prompt.
  struct sigaction sa {};
  sa.sa_handler = on_sigint;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, nullptr);

  ax::Term term(cfg.color);
  const bool may_ask = isatty(STDIN_FILENO);
  if (!in.command.empty() && in.command != "team") return run_command(in, term, may_ask);
  if (!in.agent_id.empty()) drive_agent(in, term, may_ask);
  return run_session(in, term, may_ask, resume_token, program);
}

}  // namespace
