#include <curl/curl.h>
#include <signal.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

#include "acp.hpp"
#include "agent.hpp"
#include "mcp.hpp"
#include "term_ui.hpp"

namespace {

void on_sigint(int) { ax::g_cancel.store(true); }

void usage() {
  std::puts(
      "ax " AX_VERSION " - a fast, minimal coding agent\n\n"
      "usage:\n"
      "  ax [options] [prompt]      run a prompt once, or start an interactive session\n"
      "  ax -a <agent> [prompt]     drive another ACP agent (claude, codex, gemini, fx, opencode)\n"
      "  ax acp                     run as an ACP agent on stdio (for Zed, gx, ...)\n"
      "  ax agents                  list ACP agents ax can drive\n"
      "  ax mcp                     connect to configured MCP servers and list their tools\n\n"
      "options:\n"
      "  -a, --agent <id>      use an ACP agent instead of the Claude API\n"
      "  -m, --model <id>      model (default claude-opus-5-5, or $AX_MODEL)\n"
      "  -e, --effort <level>  low | medium | high | xhigh | max (default high)\n"
      "  -y, --yolo            run tools without asking for approval\n"
      "      --no-thinking     do not show the model's thinking summaries\n"
      "      --no-fallback     disable server-side refusal fallbacks\n"
      "      --no-mcp          do not start MCP servers\n"
      "      --no-compact      disable automatic server-side context compaction\n"
      "      --no-feedback     no syntax checks, change reports or repeat notes on tool results\n"
      "      --no-color        plain output\n"
      "  -h, --help            show this help\n"
      "  -v, --version         print the version\n\n"
      "files:\n"
      "  ~/.ax/mcp.json, ./.mcp.json   MCP servers ({\"mcpServers\": {...}}; project files need trust)\n"
      "  ~/.ax/agents.json             extra ACP agents ({\"agents\": {id: {command, args, env}}});\n"
      "                                ~/.gx/agents.json is read too\n\n"
      "environment:\n"
      "  ANTHROPIC_API_KEY     API key (or ANTHROPIC_AUTH_TOKEN for an OAuth token)\n"
      "  ANTHROPIC_BASE_URL    API base URL (default https://api.anthropic.com)\n\n"
      "interactive commands: /compact  /clear  /usage  /mcp  /exit   (end a line with \\ to continue it)");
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
  if (const char* m = env("AX_MODEL")) cfg.model = m;
  cfg.color = isatty(STDOUT_FILENO) && !env("NO_COLOR");
  std::string prompt, agent_id, command;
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
    else if (a == "-m" || a == "--model") cfg.model = next("--model");
    else if (a == "-e" || a == "--effort") cfg.effort = next("--effort");
    else if (a == "-y" || a == "--yolo") cfg.yolo = true;
    else if (a == "--no-thinking") cfg.show_thinking = false;
    else if (a == "--no-fallback") cfg.fallbacks = false;
    else if (a == "--no-mcp") use_mcp = false;
    else if (a == "--no-compact") cfg.auto_compact = false;
    else if (a == "--no-feedback") cfg.feedback = false;
    else if (a == "--no-color") cfg.color = false;
    else if (a == "--") {
      for (++i; i < argc; ++i) prompt += (prompt.empty() ? "" : " ") + std::string(argv[i]);
    } else if (!a.empty() && a[0] == '-') {
      std::fprintf(stderr, "ax: unknown option %s (try --help)\n", a.c_str());
      return 2;
    } else if (prompt.empty() && command.empty() && (a == "acp" || a == "agents" || a == "mcp")) {
      command = a;
    } else {
      prompt += (prompt.empty() ? "" : " ") + a;
    }
  }

  if (const char* k = env("ANTHROPIC_API_KEY")) cfg.api_key = k;
  else if (const char* t = env("ANTHROPIC_AUTH_TOKEN")) cfg.auth_token = t;
  if (const char* u = env("ANTHROPIC_BASE_URL")) {
    cfg.base_url = u;
    while (!cfg.base_url.empty() && cfg.base_url.back() == '/') cfg.base_url.pop_back();
  }
  cfg.cwd = std::filesystem::current_path().string();
  signal(SIGPIPE, SIG_IGN);
  curl_global_init(CURL_GLOBAL_DEFAULT);

  if (command == "acp") return ax::run_acp_agent(cfg);  // stdout is the protocol from here on

  // No SA_RESTART: a Ctrl-C must interrupt a blocking read at the prompt.
  struct sigaction sa {};
  sa.sa_handler = on_sigint;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, nullptr);

  ax::Term term(cfg.color);
  bool tty_in = isatty(STDIN_FILENO);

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
    mcp.wait_ready();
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

  if (cfg.api_key.empty() && cfg.auth_token.empty()) {
    std::fputs("ax: set ANTHROPIC_API_KEY (or ANTHROPIC_AUTH_TOKEN), or use an ACP agent: ax -a claude\n", stderr);
    return 1;
  }

  ax::McpManager mcp;
  if (use_mcp) mcp.start(mcp_servers(cfg.cwd, term, tty_in), cfg.cwd);  // connects while you type
  ax::TerminalFrontend fe(term, cfg.show_thinking);
  ax::Agent agent(cfg, &fe, &mcp, &ax::g_cancel);

  if (!prompt.empty()) {
    agent.run_turn(prompt);
  } else {
    term.styled(ax::ansi::bold, "ax");
    term.styled(ax::ansi::dim, " · " + cfg.model + " · " + cfg.cwd + "\n");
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
  std::fflush(stdout);
  std::_Exit(0);  // MCP children get EOF on stdin and exit
}
