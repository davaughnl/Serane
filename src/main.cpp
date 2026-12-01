#include <curl/curl.h>
#include <signal.h>
#include <unistd.h>

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

#include "chatgpt.hpp"
#include "provider.hpp"
#include "acp.hpp"
#include "agent.hpp"
#include "login_env.hpp"
#include "mcp.hpp"
#include "process.hpp"
#include "term_ui.hpp"

namespace {

void on_sigint(int) { ax::g_cancel.store(true); }

void usage() {
  std::puts(
      "ax " AX_VERSION " - a fast, minimal coding agent\n\n"
      "usage:\n"
      "  ax [options] [prompt]      run a prompt once, or start an interactive session\n"
      "  ax -a <agent> [prompt]     drive another ACP agent (claude, codex, gemini, fx, grok, opencode)\n"
      "  ax login | ax logout       sign in with ChatGPT, to use your ChatGPT plan, or sign out\n"
      "  ax models [-p <provider>]  list a provider's models\n"
      "  ax acp                     run as an ACP agent on stdio (for Zed, gx, ...)\n"
      "  ax agents                  list ACP agents ax can drive\n"
      "  ax mcp                     connect to configured MCP servers and list their tools\n\n"
      "options:\n"
      "  -p, --provider <id>   anthropic | chatgpt (or codex) | openai | vercel | xai (or grok) | opencode |\n"
      "                        opencode-go (or $AX_PROVIDER; by default, the one you have set up)\n"
      "  -a, --agent <id>      use an ACP agent instead\n"
      "  -m, --model <id>      model (or $AX_MODEL; the default depends on the provider)\n"
      "  -e, --effort <level>  low | medium | high | xhigh | max (default high), or default to let the\n"
      "                        model choose (for models without reasoning; not for Claude)\n"
      "  -y, --yolo            run tools without asking for approval\n"
      "      --max-turns <n>   stop after n model requests per prompt\n"
      "      --no-thinking     do not show the model's thinking summaries\n"
      "      --no-fallback     disable server-side refusal fallbacks\n"
      "      --no-mcp          do not start MCP servers\n"
      "      --no-compact      disable automatic context compaction\n"
      "      --no-feedback     no syntax checks, change reports or stale-file notes\n"
      "      --no-instructions do not load AGENTS.md or CLAUDE.md files\n"
      "      --no-color        plain output\n"
      "  -h, --help            show this help\n"
      "  -v, --version         print the version\n\n"
      "files:\n"
      "  ~/.ax/mcp.json, ./.mcp.json   MCP servers ({\"mcpServers\": {...}}; project files need trust)\n"
      "  AGENTS.md (or CLAUDE.md)      project instructions; ~/.ax/AGENTS.md applies to all projects\n"
      "  ~/.ax/agents.json             extra ACP agents ({\"agents\": {id: {command, args, env}}});\n"
      "                                ~/.gx/agents.json is read too\n\n"
      "exit status for a single prompt: 0 finished, 130 interrupted, 1 anything else (an API\n"
      "error, a refusal, a denied tool call, or a token or --max-turns limit)\n\n"
      "environment:\n"
      "  ANTHROPIC_API_KEY (or ANTHROPIC_AUTH_TOKEN), OPENAI_API_KEY, AI_GATEWAY_API_KEY (vercel),\n"
      "  XAI_API_KEY, OPENCODE_API_KEY    API keys. chatgpt uses `ax login` instead\n"
      "  ANTHROPIC_BASE_URL, OPENAI_BASE_URL, AI_GATEWAY_BASE_URL, XAI_BASE_URL, OPENCODE_BASE_URL\n"
      "                                   other addresses to send requests to\n\n"
      "interactive commands: /compact  /clear  /usage  /mcp  /ps  /stop <id>  /exit   (end a line with \\ to continue it)");
}

const char* env(const char* k) {
  const char* v = std::getenv(k);
  return (v && *v) ? v : nullptr;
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
  ax::Config cfg;
  cfg.color = isatty(STDOUT_FILENO) && !env("NO_COLOR");
  std::string prompt, agent_id, command, provider, model;
  bool use_mcp = true;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&](const char* flag) -> std::string {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "ax: %s needs a value\n", flag);
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "-h" || a == "--help") { usage(); return 0; }
    if (a == "-v" || a == "--version") { std::puts("ax " AX_VERSION); return 0; }
    if (a == "-a" || a == "--agent") agent_id = next("--agent");
    else if (a == "-p" || a == "--provider") provider = next("--provider");
    else if (a == "-m" || a == "--model") model = next("--model");
    else if (a == "-e" || a == "--effort") cfg.effort = next("--effort");
    else if (a == "-y" || a == "--yolo") cfg.yolo = true;
    else if (a == "--max-turns") {
      const std::string v = next("--max-turns");
      auto [end, err] = std::from_chars(v.data(), v.data() + v.size(), cfg.max_turns);
      if (err != std::errc() || end != v.data() + v.size() || cfg.max_turns < 1) {
        std::fprintf(stderr, "ax: --max-turns needs a positive number\n");
        return 2;
      }
    }
    else if (a == "--no-thinking") cfg.show_thinking = false;
    else if (a == "--no-fallback") cfg.fallbacks = false;
    else if (a == "--no-mcp") use_mcp = false;
    else if (a == "--no-compact") cfg.auto_compact = false;
    else if (a == "--no-feedback") cfg.feedback = false;
    else if (a == "--no-instructions") cfg.instructions = false;
    else if (a == "--no-color") cfg.color = false;
    else if (a == "--") {
      for (++i; i < argc; ++i) prompt += (prompt.empty() ? "" : " ") + std::string(argv[i]);
    } else if (!a.empty() && a[0] == '-') {
      std::fprintf(stderr, "ax: unknown option %s (try --help)\n", a.c_str());
      return 2;
    } else if (prompt.empty() && command.empty() && (a == "acp" || a == "agents" || a == "mcp" || a == "login" || a == "logout" || a == "models")) {
      command = a;
    } else {
      prompt += (prompt.empty() ? "" : " ") + a;
    }
  }

  if (!agent_id.empty() && cfg.max_turns > 0) {
    std::fprintf(stderr, "ax: --max-turns can't be used with --agent\n");
    return 2;
  }

  // Before reading any settings, and before any thread starts.
  if (command == "acp" && !ax::load_login_env())
    std::fputs("ax: couldn't load your login shell's environment, so some commands may not be found\n", stderr);

  cfg.cwd = std::filesystem::current_path().string();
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

  if (command == "login" || command == "logout" || command == "models") {
    if (!prompt.empty()) {
      std::fprintf(stderr, "ax: %s doesn't take anything else. To send a prompt that starts with it, use: ax -- %s ...\n",
                   command.c_str(), command.c_str());
      return 2;
    }
    if (command != "models") return command == "login" ? ax::chatgpt_login() : ax::chatgpt_logout();
  }

  if (command == "models") {
    std::string error;
    std::vector<std::string> models;
    if (!ax::set_provider(cfg, provider, model, error, false) || !ax::list_models(cfg, models, error)) {
      std::fprintf(stderr, "ax: %s\n", ax::visible(error).c_str());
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
      term.out("no MCP servers configured (~/.ax/mcp.json or ./.mcp.json)\n");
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
    auto servers = use_mcp ? mcp_servers(cfg.cwd, term, tty_in) : std::vector<ax::McpServerConfig>{};
    int rc = ax::run_acp_client(agent_id, cfg, prompt, servers);
    std::fflush(stdout);
    std::_Exit(rc);
  }

  if (std::string error; !ax::set_provider(cfg, provider, model, error)) {
    std::fprintf(stderr, "ax: %s\n", error.c_str());
    return 1;
  }

  ax::stop_processes_on({SIGTERM, SIGHUP});
  ax::McpManager mcp;
  if (use_mcp) mcp.start(mcp_servers(cfg.cwd, term, tty_in), cfg.cwd);  // connects while you type
  ax::TerminalFrontend fe(term, cfg.show_thinking);
  ax::Agent agent(cfg, &fe, &mcp, &ax::g_cancel);

  int rc = 0;
  if (!prompt.empty()) {
    rc = ax::exit_code(agent.run_turn(prompt));
    if (!agent.processes().list().empty()) term.styled(ax::ansi::yellow, "stopping these processes, because ax is exiting\n");
  } else {
    term.styled(ax::ansi::bold, "ax");
    term.styled(ax::ansi::dim, " · " + cfg.provider + " · " + cfg.model + " · " + cfg.cwd + "\n");
    if (cfg.provider == "chatgpt")
      term.styled(ax::ansi::dim, "Using ChatGPT plan · manage usage: https://chatgpt.com/settings/usage\n");
    term.styled(ax::ansi::dim, "Ctrl-C interrupts · /mcp lists MCP servers · /exit or Ctrl-D quits\n\n");
    for (;;) {
      term.styled(ax::ansi::bold, "›");
      term.out(" ");
      std::string input;
      ax::ReadResult r = ax::read_prompt(input, term);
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
      if (input == "/clear") {
        agent.clear();
        term.out("conversation cleared\n");
        continue;
      }
      if (input == "/compact") {
        if (agent.compact()) term.styled(ax::ansi::dim, "conversation compacted into a summary\n");
        continue;
      }
      if (input == "/ps" || input.rfind("/stop ", 0) == 0) {
        if (input != "/ps" && !agent.processes().stop(std::atoi(input.c_str() + 6)))
          term.styled(ax::ansi::yellow, "no such process\n");
        auto lines = agent.processes().list();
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
        const auto& u = agent.totals();
        term.out("input " + ax::fmt_tokens(u.input) + " · cache read " + ax::fmt_tokens(u.cache_read) +
                 " · cache write " + ax::fmt_tokens(u.cache_write) + " · output " + ax::fmt_tokens(u.output) +
                 " · context " + ax::fmt_tokens(agent.context_tokens()) + "\n");
        continue;
      }
      agent.run_turn(input);
      term.out("\n");
    }
  }
  ax::stop_all_processes();
  std::fflush(stdout);
  std::_Exit(rc);  // MCP children get EOF on stdin and exit
}
