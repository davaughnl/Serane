#include <curl/curl.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "chatgpt.hpp"
#include "provider.hpp"
#include <sys/stat.h>

#include "acp.hpp"
#include "agent.hpp"
#include "calls.hpp"
#include "composer.hpp"
#include "history.hpp"
#include "login_env.hpp"
#include "mcp.hpp"
#include "process.hpp"
#include "session.hpp"
#include "team_cli.hpp"
#include "term_ui.hpp"
#include "undo.hpp"

namespace {

void on_sigint(int) { ax::g_cancel.store(true); }

void usage() {
  std::puts(
      "gx " GX_VERSION " - a fast, minimal coding agent\n\n"
      "usage:\n"
      "  gx [options] [prompt]      run a prompt once, or start an interactive session\n"
      "  gx -a <agent> [prompt]     drive another ACP agent (claude, codex, gemini, fx, grok, opencode)\n"
      "  gx login | gx logout       sign in with ChatGPT, to use your ChatGPT plan, or sign out\n"
      "  gx models [-p <provider>]  list a provider's models\n"
      "  gx undo | gx redo          undo the file changes of the last turn, or take that back\n"
      "  gx restore [<id>]          list the saved states of this project's files, or go back to one (-y: don't ask)\n"
      "  gx acp                     run as an ACP agent on stdio (for Zed, the gx app, ...)\n"
      "  gx sessions [--all]        list the conversations saved in this folder, or in all of them\n"
      "  gx sessions <chat>         show one\n"
      "  gx agents                  list ACP agents gx can drive\n"
      "  gx team                    list team-mode roles and the model that fills each\n"
      "  gx mcp                     connect to configured MCP servers and list their tools\n\n"
      "options:\n"
      "  -c, --continue        continue the last conversation in this folder\n"
      "  -r, --resume          choose a conversation from this folder to continue\n"
      "      --session <id>    continue this one\n"
      "      --fork            with one of those: continue a copy, and leave the original as it is\n"
      "      --at <n>          with --fork: keep only its first n turns\n"
      "      --attach <chat>   give the model a past conversation as background (can be repeated)\n"
      "                        <chat> is an id, or some of its turns: <id>:3 or <id>:2-5\n"
      "      --no-undo         do not save the project's files, so changes can't be undone\n"
      "      --no-save         do not save the conversation in ~/.gx-cli/sessions\n"
      "  -p, --provider <id>   anthropic | chatgpt (or codex) | openai | vercel | xai (or grok) | opencode |\n"
      "                        opencode-go | deepseek | groq | configured id (or $GX_PROVIDER)\n"
      "  -a, --agent <id>      use an ACP agent instead\n"
      "  -m, --model <id>      model (or $GX_MODEL; the default depends on the provider)\n"
      "  -e, --effort <level>  low | medium | high | xhigh | max (default high), or default to let the\n"
      "                        model choose (for models without reasoning; not for Claude)\n"
      "  -y, --yolo            run tools without asking for approval\n"
      "      --team, --no-team team mode: the model can run tasks in parallel child agents, in roles\n"
      "                        set in team.json (or $GX_TEAM=on|off; default off)\n"
      "      --max-turns <n>   stop after n model requests per prompt\n"
      "      --no-thinking     do not show the model's thinking summaries\n"
      "      --no-fallback     disable server-side refusal fallbacks\n"
      "      --no-mcp          do not start MCP servers\n"
      "      --no-compact      disable automatic context compaction\n"
      "      --compact-at <n>  compact at this share of the context window, such as 60%, or this many\n"
      "                        tokens, such as 200000 (or $GX_COMPACT_AT; default 50%)\n"
      "      --no-feedback     no syntax checks, change reports or stale-file notes\n"
      "      --no-watch        find changed files with full workspace listings, not a file watcher\n"
      "      --no-wake         don't let the model be woken by processes, files or timers while you're idle\n"
      "      --max-wakes <n>   woken turns in a row without a message from you (default 5)\n"
      "      --no-instructions do not load AGENTS.md or CLAUDE.md files\n"
      "      --no-color        plain output\n"
      "  -h, --help            show this help\n"
      "  -v, --version         print the version\n\n"
      "files:\n"
      "  ~/.gx-cli/models.json           custom providers, API formats, model limits and compatibility\n"
      "  ~/.gx-cli/mcp.json, ./.mcp.json  MCP servers ({\"mcpServers\": {...}}; project files need trust)\n"
      "  AGENTS.md (or CLAUDE.md)         project instructions; ~/.gx-cli/AGENTS.md applies to all projects\n"
      "  ~/.gx-cli/team.json, ./.gx-cli/team.json\n"
      "                                   team-mode roles ({\"enabled\", \"roles\": {name: {provider, model,\n"
      "                                   ...}}}; project files need trust)\n"
      "  ~/.gx-cli/agents.json            extra ACP agents ({\"agents\": {id: {command, args, env}}});\n"
      "                                   ~/.gx/agents.json is read too\n\n"
      "exit status for a single prompt: 0 finished, 130 interrupted, 1 anything else (an API\n"
      "error, a refusal, a denied tool call, or a token or --max-turns limit)\n\n"
      "environment:\n"
      "  ANTHROPIC_API_KEY (or ANTHROPIC_AUTH_TOKEN), OPENAI_API_KEY, AI_GATEWAY_API_KEY (vercel),\n"
      "  XAI_API_KEY, OPENCODE_API_KEY, DEEPSEEK_API_KEY, GROQ_API_KEY\n"
      "                                   API keys. chatgpt uses `gx login` instead\n"
      "  ANTHROPIC_BASE_URL, OPENAI_BASE_URL, AI_GATEWAY_BASE_URL, XAI_BASE_URL, OPENCODE_BASE_URL\n"
      "                                   other addresses to send requests to\n"
      "  DEEPSEEK_BASE_URL, GROQ_BASE_URL  other Chat Completions endpoints\n"
      "  GX_MODELS_FILE                   another path instead of ~/.gx-cli/models.json\n"
      "  GX_USAGE_LOG                     where token counts of each request go (default\n"
      "                                   ~/.gx-cli/usage.jsonl; off to turn it off)\n"
      "  GX_TOOL_PREVIEWS                 on for smaller build and MCP previews (default: off)\n"
      "  GX_CACHE_RETENTION               short (default), long (Anthropic 1h, OpenAI 12h/24h, at a higher\n"
      "                                   write price) or none\n"
      "  GX_CACHE_WARMING                 idle (default): while gx waits for you, refresh Claude's prompt\n"
      "                                   cache before it expires when that pays for itself; off\n"
      "  GX_FOLD_RESULTS                  auto (default): older tool results shrink to their first, last and\n"
      "                                   error lines when the prompt cache has expired or it pays; off\n"
      "  GX_CONTEXT_WINDOW                the model's context window in tokens (default: from the catalog or\n"
      "                                   models.json, else learned from errors)\n"
      "  GX_COMPACT_AT                    when automatic compaction starts: a share of the context window,\n"
      "                                   such as 60%, or a number of tokens (default 50%; 150000 if the\n"
      "                                   window isn't known)\n"
      "  GX_PASS_KEYS                     the API keys above that commands and MCP servers may have, such\n"
      "                                   as OPENAI_API_KEY,XAI_API_KEY (default: none)\n\n"
      "while gx works: Enter queues a message, which the model gets after its current tool calls, or as\n"
      "the next prompt. Ctrl-S sends it now: a reply is interrupted, and a command keeps running in the\n"
      "background. Up takes queued messages back. Ctrl-C stops, and sends nothing.\n\n"
      "interactive commands: /compact  /clear  /usage  /mcp  /ps  /stop <id>  /exit   (end a line with \\ to continue it)\n"
      "  /team [on|off]    list team-mode roles, or turn team mode on or off for new conversations\n"
      "  /history [all]    list saved conversations, numbered; <chat> below can be one of these numbers\n"
      "  /show [<chat>]    show this conversation, or another one, with its turns numbered\n"
      "  /resume [<chat>]  switch to another conversation from this folder\n"
      "  /undo  /redo      undo the file changes of the last turn, or take that back\n"
      "  /restore [<id>]   list the saved states of this project's files, or go back to one\n"
      "  /fork [<n>]       switch to a copy of this conversation, or of its first n turns\n"
      "  /attach <chat>    give the model a past conversation with your next message; /detach undoes it");
}

const char* env(const char* k) {
  const char* v = std::getenv(k);
  return (v && *v) ? v : nullptr;
}

constexpr size_t kListed = 20;  // conversations shown at once in an interactive list

// Commands for ax itself, which wait until the turn ends if they are queued.
bool is_command(const std::string& text) {
  static const std::vector<std::string> names = {"/exit", "/quit", "/clear", "/compact", "/ps", "/stop", "/mcp", "/usage",
                                                 "/history", "/show", "/resume", "/fork", "/attach", "/detach", "/undo", "/redo", "/restore", "/team"};
  return std::find(names.begin(), names.end(), text.substr(0, text.find_first_of(" \t\n"))) != names.end();
}

// Lets the user look at conversations and choose one to continue. Returns its id, or "" if they didn't.
std::string choose_session(const std::vector<ax::SessionInfo>& sessions, ax::Term& term) {
  const size_t n = std::min(sessions.size(), kListed);
  ax::print_sessions(term, sessions, kListed, false);
  if (!ax::can_ask_user()) {
    std::fflush(stdout);
    std::fputs("gx: choosing a conversation needs a terminal; use --session <id>\n", stderr);
    return "";
  }
  for (;;) {
    term.styled(ax::ansi::yellow, "continue which one? [1-" + std::to_string(n) + ", v1 to view one, or Enter to cancel] ");
    std::string ans;
    const ax::ReadResult r = ax::read_line(ans);
    term.mark_line_start();
    if (r != ax::ReadResult::Line || ans.empty()) return "";
    const bool view = ans[0] == 'v';
    size_t k = 0;
    auto [end, err] = std::from_chars(ans.data() + (view ? 1 : 0), ans.data() + ans.size(), k);
    if (err != std::errc() || end != ans.data() + ans.size() || k < 1 || k > n) continue;
    if (!view) return sessions[k - 1].id;
    std::string error;
    if (!ax::print_chat(term, {sessions[k - 1].id}, error)) term.styled(ax::ansi::yellow, ax::visible(error) + "\n");
    term.out("\n");
  }
}

// What to continue, and how.
struct Open {
  std::string id;
  bool fork = false, ours = false;        // see SessionLog::fork
  size_t turns = 0;                       // for a fork: how many to keep (0 for all of them)
  std::string provider, model, effort;    // chosen by the user ("" to keep the saved ones)
};

// Opens or forks a saved conversation and sets cfg up for it. Everything else that can fail
// is checked first, so a fork isn't left behind.
bool open_session(const Open& what, ax::Config& cfg, std::unique_ptr<ax::SessionLog>& log, ax::SavedSession& saved,
                  std::string& error) {
  ax::SessionInfo info;
  if (!ax::find_session(what.id, info, error)) return false;
  if (info.cwd != cfg.cwd) {
    error = "session " + what.id + " is from another folder; run gx from " + info.cwd + " to continue it";
    return false;
  }
  // Another provider may not be able to read the history, and it would also send it to someone new.
  if (!what.provider.empty()) {
    const ax::Provider* p = ax::find_provider(what.provider);
    if (!p || p->id != info.provider) {
      error = "session " + what.id + " uses " + info.provider + ", and can't be continued with " + what.provider;
      return false;
    }
  }
  if (!ax::set_provider(cfg, info.provider, what.model.empty() ? info.model : what.model, error)) return false;
  log = std::make_unique<ax::SessionLog>();
  if (what.fork ? !log->fork(what.id, what.turns, what.ours, saved, error) : !log->open(what.id, saved, error)) return false;
  if (what.model.empty()) cfg.model = saved.model;
  cfg.effort = what.effort.empty() ? saved.effort : what.effort;
  return true;
}

// Adds a past conversation to what goes with the next prompt, and says so.
bool attach(ax::Agent& agent, const ax::Reference& ref, ax::Term& term, std::string& error) {
  size_t total = ref.text.size();
  for (const auto& a : agent.attachments()) total += a.text.size();
  if (total > ax::kMaxReferences) {
    error = "that's too much to attach to one message; choose fewer turns, such as <chat>:2-5";
    return false;
  }
  term.styled(ax::ansi::dim, "attached " + ref.label + " (about " + ax::fmt_tokens(static_cast<int64_t>(ref.text.size() / 4)) +
                                 " tokens)\n");
  if (!ref.left_out.empty())
    term.styled(ax::ansi::yellow, "  turns " + ref.left_out + " don't fit; you can attach them separately\n");
  if (const std::string& now = agent.config().provider; ref.provider != now)
    term.styled(ax::ansi::yellow, "  it was with " + ref.provider + ", and will be sent to " + now + "\n");
  agent.attach(ref.label, ref.text);
  return true;
}

void print_start(ax::Term& term, const ax::Config& cfg) {
  term.styled(ax::ansi::bold, "gx");
  term.styled(ax::ansi::dim, " · " + cfg.provider + " · " + cfg.model + " · " + cfg.cwd + "\n");
  if (cfg.team) term.styled(ax::ansi::dim, "team mode: the model can delegate to roles in team.json (/team lists them)\n");
  if (cfg.provider == "chatgpt")
    term.styled(ax::ansi::dim, "Using ChatGPT plan · manage usage: https://chatgpt.com/settings/usage\n");
}

void print_continuing(ax::Term& term, const ax::Agent& agent, const std::string& title, const std::string& forked_from) {
  term.styled(ax::ansi::dim, (forked_from.empty() ? "Continuing " : "Forked " + forked_from + " as ") + agent.session_id() + ": ");
  term.out(title + "\n");
  if (!forked_from.empty()) term.styled(ax::ansi::dim, "The original is unchanged. Files weren't changed back.\n");
  std::string reply = agent.last_reply();
  constexpr size_t kShown = 1500;
  if (reply.size() > kShown) {
    size_t cut = reply.size() - kShown;
    while (cut < reply.size() && (static_cast<unsigned char>(reply[cut]) & 0xC0) == 0x80) ++cut;
    reply = "…" + reply.substr(cut);
  }
  if (!reply.empty()) term.out("\n" + reply);
  term.ensure_newline();
  term.out("\n");
}

// MCP servers from the user's config plus the project's, if the user trusts it.
std::vector<ax::McpServerConfig> mcp_servers(const std::string& cwd, ax::Term& term, bool may_ask) {
  std::vector<std::string> warnings;
  std::vector<ax::McpServerConfig> out;
  for (auto& f : ax::load_mcp_config(cwd, warnings)) {
    if (f.project && !f.servers.empty() && !ax::project_trusted(cwd)) {
      std::string names;
      for (const auto& s : f.servers) names += (names.empty() ? "" : ", ") + s.name;
      if (!may_ask) {
        term.styled(ax::ansi::yellow, "skipping " + f.path + " (" + names + "): folder not trusted yet\n");
        continue;
      }
      term.styled(ax::ansi::yellow, f.path + " wants to start MCP servers: " + names + "\n");
      ax::discard_pending_input();
      term.styled(ax::ansi::dim, "  they run commands on this machine. Trust this folder? [y/N] ");
      std::string ans;
      ax::ReadResult r = ax::read_line(ans);
      term.mark_line_start();
      if (r != ax::ReadResult::Line || (ans != "y" && ans != "Y" && ans != "yes")) continue;
      ax::trust_project(cwd);
    }
    for (auto& s : f.servers) out.push_back(std::move(s));
  }
  for (const auto& w : warnings) term.styled(ax::ansi::yellow, "warning: " + w + "\n");
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  // Run by commands, so it's kept apart from everything else gx does.
  if (argc > 2 && std::string(argv[1]) == "mcp" && std::string(argv[2]) == "call") return ax::run_mcp_call(argc - 3, argv + 3);

  ax::Config cfg;
  cfg.color = isatty(STDOUT_FILENO) && !env("NO_COLOR");
  std::string prompt, agent_id, command, provider, model;
  Open what;
  std::vector<std::string> attach_args;
  bool use_mcp = true, effort_set = false, all = false, at_set = false, compact_at_set = false, resume_last = false, resume_pick = false, resume_id = false, no_save = false;
  bool no_wake = false;
  std::optional<bool> team_flag;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&](const char* flag) -> std::string {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "gx: %s needs a value\n", flag);
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "-h" || a == "--help") { usage(); return 0; }
    if (a == "-v" || a == "--version") { std::puts("gx " GX_VERSION); return 0; }
    if (a == "-a" || a == "--agent") agent_id = next("--agent");
    else if (a == "-p" || a == "--provider") provider = next("--provider");
    else if (a == "-m" || a == "--model") model = next("--model");
    else if (a == "-e" || a == "--effort") {
      cfg.effort = next("--effort");
      effort_set = true;
    }
    else if (a == "-c" || a == "--continue") resume_last = true;
    else if (a == "-r" || a == "--resume") resume_pick = true;
    else if (a == "--session") {
      what.id = next("--session");
      resume_id = true;
    }
    else if (a == "--fork") what.fork = true;
    else if (a == "--at") {
      const std::string v = next("--at");
      auto [end, err] = std::from_chars(v.data(), v.data() + v.size(), what.turns);
      if (err != std::errc() || end != v.data() + v.size() || what.turns < 1) {
        std::fprintf(stderr, "gx: --at needs a positive number\n");
        return 2;
      }
      at_set = true;
    }
    else if (a == "--attach") attach_args.push_back(next("--attach"));
    else if (a == "--all") all = true;
    else if (a == "--no-save") no_save = true;
    else if (a == "--no-undo") cfg.undo = false;
    else if (a == "-y" || a == "--yolo") cfg.yolo = true;
    else if (a == "--no-wake") no_wake = true;
    else if (a == "--team" || a == "--no-team") team_flag = a == "--team";
    else if (a == "--max-wakes") {
      const std::string v = next("--max-wakes");
      auto [end, err] = std::from_chars(v.data(), v.data() + v.size(), cfg.max_wakes);
      if (err != std::errc() || end != v.data() + v.size() || cfg.max_wakes < 1) {
        std::fprintf(stderr, "gx: --max-wakes needs a positive number\n");
        return 2;
      }
    }
    else if (a == "--max-turns") {
      const std::string v = next("--max-turns");
      auto [end, err] = std::from_chars(v.data(), v.data() + v.size(), cfg.max_turns);
      if (err != std::errc() || end != v.data() + v.size() || cfg.max_turns < 1) {
        std::fprintf(stderr, "gx: --max-turns needs a positive number\n");
        return 2;
      }
    }
    else if (a == "--no-thinking") cfg.show_thinking = false;
    else if (a == "--no-fallback") cfg.fallbacks = false;
    else if (a == "--no-mcp") use_mcp = false;
    else if (a == "--no-compact") cfg.auto_compact = false;
    else if (a == "--compact-at") {
      if (!cfg.compact_at.parse(next("--compact-at"))) {
        std::fprintf(stderr, "gx: --compact-at needs a share such as 60%% (1-95%%) or a number of tokens such as 200000\n");
        return 2;
      }
      compact_at_set = true;
    }
    else if (a == "--no-feedback") cfg.feedback = false;
    else if (a == "--no-watch") cfg.watch = false;
    else if (a == "--no-instructions") cfg.instructions = false;
    else if (a == "--no-color") cfg.color = false;
    else if (a == "--") {
      for (++i; i < argc; ++i) prompt += (prompt.empty() ? "" : " ") + std::string(argv[i]);
    } else if (!a.empty() && a[0] == '-') {
      std::fprintf(stderr, "gx: unknown option %s (try --help)\n", a.c_str());
      return 2;
    } else if (prompt.empty() && command.empty() && (a == "acp" || a == "agents" || a == "mcp" || a == "login" || a == "logout" || a == "models" ||
               a == "undo" || a == "redo" || a == "restore" || a == "undo-cleanup" || a == "team" ||
                                                        a == "sessions")) {
      command = a;
    } else {
      prompt += (prompt.empty() ? "" : " ") + a;
    }
  }

  if (!agent_id.empty() && cfg.max_turns > 0) {
    std::fprintf(stderr, "gx: --max-turns can't be used with --agent\n");
    return 2;
  }

  const bool resuming = resume_last || resume_pick || resume_id;
  if (resume_last + resume_pick + resume_id + no_save > 1) {
    std::fprintf(stderr, "gx: use only one of --continue, --resume, --session and --no-save\n");
    return 2;
  }
  if (what.fork && !resuming) {
    std::fprintf(stderr, "gx: --fork needs one of --continue, --resume and --session\n");
    return 2;
  }
  if (at_set && !what.fork) {
    std::fprintf(stderr, "gx: --at needs --fork\n");
    return 2;
  }
  if (all && command != "sessions") {
    std::fprintf(stderr, "gx: --all is only for gx sessions\n");
    return 2;
  }
  if ((resuming || !attach_args.empty()) && (!agent_id.empty() || !command.empty())) {
    std::fprintf(stderr, "gx: --continue, --resume, --session and --attach can't be used with %s\n",
                 agent_id.empty() ? command.c_str() : "--agent");
    return 2;
  }

  if (command == "acp" && prompt == "login") {  // how ACP clients start the sign-in that `gx acp` offers
    command = "login";
    prompt.clear();
  }

  // Before reading any settings, and before any thread starts.
  if (command == "acp") {
    if (!ax::load_login_env())
      std::fputs("gx: couldn't load your login shell's environment, so some commands may not be found\n", stderr);
    ax::reload_providers();
  }

  cfg.cwd = std::filesystem::current_path().string();
  if (const char* v = std::getenv("GX_TOOL_PREVIEWS"); v && *v) {
    const std::string mode = v;
    if (mode != "on" && mode != "off") {
      std::fprintf(stderr, "gx: GX_TOOL_PREVIEWS must be on or off\n");
      return 2;
    }
    cfg.tool_previews = mode == "on";
  }
  // Token counts of every request, for working out where usage went. GX_USAGE_LOG=off turns it off.
  if (const char* v = std::getenv("GX_USAGE_LOG"); v && *v) {
    if (std::string(v) != "off") cfg.usage_log = v;
  } else if (const std::string home = ax::expand_home("~/.gx-cli"); !home.empty() && home[0] == '/') {
    mkdir(home.c_str(), 0700);
    cfg.usage_log = home + "/usage.jsonl";
  }
  // The flag wins over the variable.
  if (const char* v = std::getenv("GX_COMPACT_AT"); v && *v && !compact_at_set && !cfg.compact_at.parse(v)) {
    std::fprintf(stderr, "gx: GX_COMPACT_AT must be a share such as 60%% (1-95%%) or a number of tokens such as 200000\n");
    return 2;
  }
  // The model's context window, for providers that don't say.
  if (const char* v = std::getenv("GX_CONTEXT_WINDOW"); v && *v) {
    char* end = nullptr;
    const long long n = std::strtoll(v, &end, 10);
    if (*end || n < 1000) {
      std::fprintf(stderr, "gx: GX_CONTEXT_WINDOW must be a number of tokens, such as 200000\n");
      return 2;
    }
    cfg.context_window = n;
  }
  if (const char* v = std::getenv("GX_CACHE_RETENTION"); v && *v) {
    const std::string r = v;
    if (r != "short" && r != "long" && r != "none") {
      std::fprintf(stderr, "gx: GX_CACHE_RETENTION must be short, long or none\n");
      return 2;
    }
    cfg.cache_retention = r;
  }
  if (const char* v = std::getenv("GX_CACHE_WARMING"); v && *v) {
    const std::string w = v;
    if (w != "idle" && w != "off") {
      std::fprintf(stderr, "gx: GX_CACHE_WARMING must be idle or off\n");
      return 2;
    }
    cfg.cache_warming = w == "idle";
  }
  if (const char* v = std::getenv("GX_FOLD_RESULTS"); v && *v) {
    const std::string f = v;
    if (f != "auto" && f != "off") {
      std::fprintf(stderr, "gx: GX_FOLD_RESULTS must be auto or off\n");
      return 2;
    }
    cfg.fold_results = f == "auto";
  }
  signal(SIGPIPE, SIG_IGN);
  signal(SIGCHLD, SIG_DFL);  // if our parent ignored it, we would never see exit codes
  curl_global_init(CURL_GLOBAL_DEFAULT);

  if (command == "acp") ax::stop_processes_on({SIGTERM, SIGHUP, SIGINT});
  if (command == "acp") return ax::run_acp_agent(cfg, provider, model);  // stdout is the protocol from here on

  // No SA_RESTART: a Ctrl-C must interrupt a blocking read at the prompt.
  struct sigaction sa {};
  sa.sa_handler = on_sigint;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, nullptr);

  ax::Term term(cfg.color);
  bool tty_in = isatty(STDIN_FILENO);

  auto fail = [&](const std::string& why) {
    std::fflush(stdout);
    std::fprintf(stderr, "gx: %s\n", ax::visible(why).c_str());
    return 1;
  };
  if (command == "sessions") {
    std::string error;
    if (!prompt.empty()) {
      ax::ChatRef ref;
      if (all || prompt.find(' ') != std::string::npos) {
        std::fprintf(stderr, "gx: use: gx sessions [--all], or gx sessions <chat>. To send a prompt that starts with it, "
                             "use: gx -- sessions ...\n");
        return 2;
      }
      if (!ax::parse_chat_ref(prompt, ax::list_sessions(cfg.cwd), ref, error) || !ax::print_chat(term, ref, error))
        return fail(error);
      return 0;
    }
    const auto sessions = ax::list_sessions(all ? "" : cfg.cwd);
    if (sessions.empty()) term.out(all ? "no saved conversations\n" : "no saved conversations from this folder (try --all)\n");
    ax::print_sessions(term, sessions, 0, all);
    return 0;
  }

  if (command == "undo-cleanup") {  // started by Undo::tidy()
    std::string error;
    if (ax::Undo(cfg.cwd).clean_up(error)) return 0;
    std::fprintf(stderr, "gx: %s\n", ax::visible(error).c_str());
    return 1;
  }

  if (command == "undo" || command == "redo" || command == "restore") {
    if (prompt.find(' ') != std::string::npos || (command != "restore" && !prompt.empty())) {
      std::fprintf(stderr, "gx: %s doesn't take that. To send a prompt that starts with it, use: gx -- %s ...\n", command.c_str(),
                   command.c_str());
      return 2;
    }
    ax::Undo undo(cfg.cwd);
    std::string note;
    return ax::undo_command(term, undo, command, prompt, !cfg.yolo, note) ? 0 : 1;
  }

  if (command == "login" || command == "logout" || command == "models") {
    if (!prompt.empty()) {
      std::fprintf(stderr, "gx: %s doesn't take anything else. To send a prompt that starts with it, use: gx -- %s ...\n",
                   command.c_str(), command.c_str());
      return 2;
    }
    if (command != "models") return command == "login" ? ax::chatgpt_login() : ax::chatgpt_logout();
  }

  if (command == "models") {
    std::string error;
    std::vector<std::string> models;
    if (!ax::set_provider(cfg, provider, model, error, false) || !ax::list_models(cfg, models, error)) {
      std::fprintf(stderr, "gx: %s\n", ax::visible(error).c_str());
      return 1;
    }
    for (const auto& name : models) term.out(ax::visible(name) + "\n");
    return 0;
  }

  if (command == "agents") {
    for (const auto& a : ax::acp_agents()) {
      std::string found;
      for (const auto& l : a.launches)
        if (found.empty() && !ax::which(l[0]).empty()) found = ax::which(l[0]);
      term.out(a.id + "  ");
      term.styled(ax::ansi::dim, a.label + "  ");
      if (found.empty()) term.styled(ax::ansi::yellow, "not found — " + a.install_hint + "\n");
      else term.styled(ax::ansi::green, found + "\n");
    }
    return 0;
  }

  if (command == "mcp") {
    auto servers = mcp_servers(cfg.cwd, term, tty_in);
    if (servers.empty()) {
      term.out("no MCP servers configured (~/.gx-cli/mcp.json or ./.mcp.json)\n");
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

  if (!agent_id.empty()) {
    ax::stop_processes_on({SIGTERM, SIGHUP});  // and put the terminal back
    auto servers = use_mcp ? mcp_servers(cfg.cwd, term, tty_in) : std::vector<ax::McpServerConfig>{};
    int rc = ax::run_acp_client(agent_id, cfg, prompt, servers);
    std::fflush(stdout);
    std::_Exit(rc);
  }

  std::vector<ax::Reference> references;
  for (const auto& arg : attach_args) {
    ax::ChatRef ref;
    std::string error;
    references.emplace_back();
    if (!ax::parse_chat_ref(arg, {}, ref, error) || !ax::make_reference(ref, references.back(), error)) return fail(error);
  }
  size_t total = 0;
  for (const auto& ref : references) total += ref.text.size();
  if (total > ax::kMaxReferences)
    return fail("that's too much to attach to one message; choose fewer turns, such as <id>:2-5");

  // Team mode: the files are only read when the flag or GX_TEAM hasn't turned it off.
  ax::TeamConfig team = ax::builtin_team();
  const char* team_env = env("GX_TEAM");
  const bool team_off = team_flag ? !*team_flag : team_env && std::string(team_env) == "off";
  if ((!team_off || command == "team") && !ax::load_team_files(cfg.cwd, term, tty_in, team)) return 1;
  bool team_on = false;
  if (std::string why; !ax::team_enabled(team_flag, team, team_on, why)) return fail(why);
  if (team_on && !resuming) ax::orchestrator_choice(team, provider, model, cfg.effort, effort_set);
  if (command == "team") {
    if (!prompt.empty()) return fail("gx team doesn't take anything else");
    if (std::string why; !ax::set_provider(cfg, provider, model, why, false)) term.styled(ax::ansi::yellow, ax::visible(why) + "\n");
    ax::print_team(term, team, cfg, team_on);
    return 0;
  }

  std::unique_ptr<ax::SessionLog> log;
  ax::SavedSession saved;
  std::string error;
  cfg.save = !no_save;
  if (resuming) {
    if (!resume_id) {
      const auto sessions = ax::list_sessions(cfg.cwd);
      if (sessions.empty()) return fail("there are no saved conversations from this folder");
      what.id = resume_last ? sessions[0].id : choose_session(sessions, term);
      if (what.id.empty()) return 1;
    }
    what.provider = provider;
    what.model = model;
    if (effort_set) what.effort = cfg.effort;
    if (!open_session(what, cfg, log, saved, error)) return fail(error);
  } else if (!ax::set_provider(cfg, provider, model, error)) {
    return fail(error);
  }
  if (!ax::apply_team(cfg, team, team_flag, term)) return 1;

  ax::stop_processes_on({SIGTERM, SIGHUP});
  ax::McpManager mcp;
  if (use_mcp) mcp.start(mcp_servers(cfg.cwd, term, tty_in), cfg.cwd);  // connects while you type
  ax::TerminalFrontend fe(term, cfg.show_thinking);
  cfg.wakes = prompt.empty() && !no_wake;  // interactive sessions only: someone sees and approves woken turns
  auto agent = std::make_unique<ax::Agent>(cfg, &fe, &mcp, &ax::g_cancel);
  const std::string title = saved.title;
  if (resuming) agent->resume(std::move(log), std::move(saved), what.fork);

  auto attach_all = [&] {
    for (const auto& ref : references)
      if (!attach(*agent, ref, term, error)) term.styled(ax::ansi::yellow, error + "\n");
  };

  int rc = 0;
  if (!prompt.empty()) {
    attach_all();
    rc = ax::exit_code(agent->run_turn(prompt));
    if (!agent->processes().list().empty()) term.styled(ax::ansi::yellow, "stopping these processes, because gx is exiting\n");
  } else {
    ax::Composer composer(term, is_command);
    fe.set_composer(&composer);
    print_start(term, cfg);
    term.styled(ax::ansi::dim, "Ctrl-C interrupts · /history lists saved chats · /mcp lists MCP servers · /exit or Ctrl-D quits\n\n");
    if (resuming) print_continuing(term, *agent, title, what.fork ? what.id : "");
    attach_all();

    std::vector<ax::SessionInfo> shown;  // the last list, for its numbers
    auto warn = [&](const std::string& why) { term.styled(ax::ansi::yellow, ax::visible(why) + "\n"); };
    auto continue_with = [&](const Open& next) {
      // Nothing happens to the current conversation unless this works.
      ax::Config next_cfg = agent->config();
      std::unique_ptr<ax::SessionLog> next_log;
      ax::SavedSession next_saved;
      if (!open_session(next, next_cfg, next_log, next_saved, error)) return warn(error);
      if (!agent->attachments().empty()) warn("the chats you attached weren't sent; attach them again here");
      const ax::Usage used = agent->totals();
      agent->clear();  // stops its processes and closes its file
      agent = std::make_unique<ax::Agent>(next_cfg, &fe, &mcp, &ax::g_cancel);
      agent->add_usage(used);
      const std::string next_title = next_saved.title;
      agent->resume(std::move(next_log), std::move(next_saved), next.fork);
      print_start(term, next_cfg);
      print_continuing(term, *agent, next_title, next.fork ? next.id : "");
    };
    // The commands for saved conversations. Returns false if it's something else.
    auto history_command = [&](const std::string& input) {
      const size_t space = input.find_first_of(" \t");
      const std::string name = input.substr(0, space);
      std::string arg = space == std::string::npos ? "" : input.substr(space);
      arg.erase(0, std::min(arg.size(), arg.find_first_not_of(" \t")));
      arg.erase(arg.find_last_not_of(" \t") + 1);
      if (name != "/history" && name != "/show" && name != "/resume" && name != "/fork" && name != "/attach" && name != "/detach")
        return false;
      const std::string current = agent->session_id();
      if (arg.find_first_of(" \t\n") != std::string::npos) {
        warn(name + " takes one thing at most (see gx --help)");
      } else if (name == "/history") {
        if (!arg.empty() && arg != "all") {
          warn("use /history or /history all");
          return true;
        }
        shown = ax::list_sessions(arg == "all" ? "" : agent->config().cwd);
        if (shown.empty()) term.out("no saved conversations\n");
        ax::print_sessions(term, shown, kListed, arg == "all");
        shown.resize(std::min(shown.size(), kListed));
      } else if (name == "/show") {
        ax::ChatRef ref{current};
        if (arg.empty() && current.empty()) warn("this conversation isn't saved");
        else if ((!arg.empty() && !ax::parse_chat_ref(arg, shown, ref, error)) || !ax::print_chat(term, ref, error)) warn(error);
      } else if (name == "/resume" || name == "/fork") {
        Open next;
        if (!agent->config().save) {
          warn("--no-save is on, so there's nowhere to save it; start gx without it");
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
            next.model = agent->config().model;
            next.effort = agent->config().effort;
            continue_with(next);
          }
          return true;
        }
        ax::ChatRef ref;
        if (arg.empty()) {
          const auto sessions = ax::list_sessions(agent->config().cwd);
          if (sessions.empty()) {
            term.out("no saved conversations\n");
            return true;
          }
          if (!ax::can_ask_user()) {
            warn("choosing a conversation needs a terminal; use /resume <id>");
            return true;
          }
          ref.id = choose_session(sessions, term);
          if (ref.id.empty()) return true;
        } else if (!ax::parse_chat_ref(arg, shown, ref, error)) {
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
        ax::ChatRef ref;
        ax::Reference reference;
        if (arg.empty()) {
          if (agent->attachments().empty()) term.out("nothing is attached; use /attach <chat> (/history lists them)\n");
          for (const auto& a : agent->attachments()) term.out("attached " + a.label + "\n");
        } else if (!ax::parse_chat_ref(arg, shown, ref, error)) {
          warn(error);
        } else if (ref.id == current) {
          warn("that's this conversation");
        } else if (!ax::make_reference(ref, reference, error) || !attach(*agent, reference, term, error)) {
          warn(error);
        }
      } else if (agent->attachments().empty()) {
        term.out("nothing is attached\n");
      } else {
        agent->attachments().clear();
        term.out("nothing will be attached to your next message\n");
      }
      return true;
    };
    for (;;) {
      // Looked up each time: /resume and /fork replace the agent, and its rules with it.
      ax::WakeHub* hub = agent->wakes();
      ax::IdleWait idle;
      if (hub) {
        idle.fd = hub->fd();
        idle.timeout = [hub] { return hub->timeout_ms(); };
        idle.ready = [hub] { return hub->has_fired() && (hub->may_wake() || hub->just_paused()); };
      }
      std::string input;
      ax::ReadResult r = ax::ReadResult::Line;
      if (composer.next(input) || composer.finish_draft(input, r)) {
        if (!input.empty() && r == ax::ReadResult::Line) term.prompt(input);
      } else {
        term.styled(ax::ansi::bold, "›");
        term.out(" ");
        r = ax::read_prompt(input, term, hub ? &idle : nullptr);
      }
      if (r == ax::ReadResult::Woken) {
        term.out("\n");
        if (!hub->may_wake()) {
          term.styled(ax::ansi::yellow, "wake rules fired, but " + std::to_string(cfg.max_wakes) +
                                            " woken turns ran in a row: they wait for your next message\n");
          continue;
        }
        const std::string note = hub->take_fired();
        if (note.empty()) continue;
        term.styled(ax::ansi::dim, "↻ woken: " + ax::visible(note.substr(2, note.find('\n') - 2)) +
                                       (note.find('\n') == std::string::npos ? "" : " (and more)") + "\n");
        hub->woke();
        composer.open();
        const std::string stop = agent->run_woken_turn(note);
        composer.close();
        if (stop != "end_turn") composer.stopped();
        term.out("\n");
        continue;
      }
      if (r == ax::ReadResult::Eof) {
        term.out("\n");
        break;
      }
      if (r == ax::ReadResult::Interrupted) {
        term.out("\n");
        continue;
      }
      if (input.find_first_not_of(" \t\r\n") == std::string::npos) continue;
      if (input == "/exit" || input == "/quit") break;
      if (input == "/wakes" || input == "/wakes off") {
        if (!hub) term.out("wakes are off (--no-wake)\n");
        else if (input == "/wakes off") term.out("cancelled " + std::to_string(hub->cancel_all()) + " wake rules\n");
        else {
          const auto lines = hub->list();
          if (lines.empty()) term.out("no wake rules\n");
          for (const auto& l : lines) term.out(l + "\n");
        }
        continue;
      }
      if (input == "/clear") {
        if (hub) hub->cancel_all();
        agent->clear();
        term.out("conversation cleared\n");
        continue;
      }
      if (history_command(input)) continue;
      if (ax::team_command(input, *agent, term)) continue;
      const std::string word = input.substr(0, input.find_first_of(" \t"));
      if (word == "/undo" || word == "/redo" || word == "/restore") {
        std::string arg = input.substr(word.size()), note;
        arg.erase(0, std::min(arg.size(), arg.find_first_not_of(" \t")));
        arg.erase(arg.find_last_not_of(" \t") + 1);
        ax::undo_command(term, agent->undo(), word.substr(1), arg, true, note);
        if (!note.empty()) agent->add_note(note);
        continue;
      }
      if (input == "/compact") {
        if (agent->compact()) term.styled(ax::ansi::dim, "conversation compacted into a summary\n");
        continue;
      }
      if (input == "/ps" || input.rfind("/stop ", 0) == 0) {
        if (input != "/ps" && !agent->processes().stop(std::atoi(input.c_str() + 6)))
          term.styled(ax::ansi::yellow, "no such process\n");
        auto lines = agent->processes().list();
        if (lines.empty()) term.out("no processes running\n");
        for (const auto& l : lines) term.out(ax::visible(l) + "\n");
        continue;
      }
      if (input == "/mcp") {
        auto lines = mcp.status_lines();
        if (lines.empty()) term.out("no MCP servers configured\n");
        for (const auto& l : lines) term.out(l + "\n");
        continue;
      }
      if (input == "/usage") {
        const auto& u = agent->totals();
        term.out("input " + ax::fmt_tokens(u.input) + " · cache read " + ax::fmt_tokens(u.cache_read) +
                 " · cache write " + ax::fmt_tokens(u.cache_write) + " · output " + ax::fmt_tokens(u.output) +
                 " · context " + ax::fmt_tokens(agent->context_tokens()) + "\n");
        continue;
      }
      composer.open();
      const std::string stop = agent->run_turn(input);
      composer.close();
      if (stop != "end_turn") composer.stopped();
      term.out("\n");
    }
    for (std::string unsent; composer.next(unsent);) warn("not sent: " + unsent);
    if (ax::WakeHub* hub = agent->wakes(); hub && !hub->empty())
      warn("wake rules end with this session: " + std::to_string(hub->list().size()) + " cancelled");
    fe.set_composer(nullptr);
    if (const std::string id = agent->session_id(); !id.empty())
      term.styled(ax::ansi::dim, "To continue this conversation: gx --session " + id + "\n");
  }
  ax::stop_all_processes();
  std::fflush(stdout);
  std::_Exit(rc);  // MCP children get EOF on stdin and exit
}
