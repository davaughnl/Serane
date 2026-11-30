# ax

A fast, minimal coding agent in C++20. One ~705 KB binary, no runtime, one dependency (libcurl).
Speaks MCP (client) and ACP (both directions). Roadmap: [SPEC.md](SPEC.md).

```
ax "add a --json flag to the CLI and update the tests"
ax                      # interactive session (Claude API, needs ANTHROPIC_API_KEY)
ax -y -e xhigh "..."    # no approval prompts, higher effort
ax -a claude            # drive Claude Code over ACP with your Claude subscription
ax -a codex             # ... Codex with your ChatGPT plan; also gemini, fx, opencode
ax agents               # which ACP agents are installed
ax mcp                  # connect configured MCP servers and list their tools
ax acp                  # run ax itself as an ACP agent (Zed, gx, ...)
```

### Feedback on tool results

ax tells the model what happened instead of making it look: after an edit it runs a parse-only syntax
check of that file (C/C++ with flags from `compile_commands.json`, Python, JSON, shell, JS, Go, Ruby, PHP);
after a command it lists the tracked or unignored files that changed while it ran; it warns when a file the
model read changed outside its tools, and when a command fails again with identical output and no detected
file changes. Checks only parse, and unsafe compiler flags and git settings from the project are not used.
`--no-feedback` turns this off. See "What makes ax different" in [SPEC.md](SPEC.md).

### MCP servers

`~/.ax/mcp.json` (user) and `./.mcp.json` (project, asks for trust once per folder), in the usual format:

```json
{"mcpServers": {
  "github": {"command": "npx", "args": ["-y", "@modelcontextprotocol/server-github"],
             "env": {"GITHUB_TOKEN": "${GITHUB_TOKEN}"}},
  "docs":   {"type": "http", "url": "https://example.com/mcp",
             "headers": {"Authorization": "Bearer ${DOCS_TOKEN}"}}
}}
```

stdio and Streamable HTTP; MCP 2026-07-28 (`server/discover`) with fallback to the 2025-11-25
`initialize` handshake. Tools appear as `mcp__<server>__<tool>`; tools marked `readOnlyHint` skip approval.
The same servers are passed to ACP agents in `ax -a` mode.

### ACP

- **Agent** (`ax acp`): add it to gx with `~/.gx/agents.json`:
  `{"agents": {"ax": {"label": "ax", "command": "/path/to/ax", "args": ["acp"], "env": {"ANTHROPIC_API_KEY": "..."}}}}`.
  In Zed, add an `agent_servers` entry with the same command. Modes `ask`/`yolo`; model and effort as config options.
- **Client** (`ax -a <id>`): built-ins `claude`, `codex`, `gemini`, `fx`, `opencode`, plus any agent in
  `~/.ax/agents.json` or `~/.gx/agents.json`. Handles sign-in, permission prompts, file reads/writes, plans,
  `/mode` and `/model`.

## Numbers (Apple Silicon, release build)

| | ax |
|---|---|
| Binary (stripped) | ~705 KB |
| Cold start (`--version`) | ~2.4 ms |
| Peak memory, full tool loop | ~3 MB footprint, ~8.5 MB RSS |
| Dependencies | libcurl (system) |

## What's inside

| File | What it does |
|---|---|
| `src/json.cpp` | JSON parser/serializer, ordered keys (prompt cache stays byte-stable), UTF-8 sanitizing |
| `src/http.cpp` | libcurl streaming POST on one reused handle (warm TLS), SSE parser |
| `src/stream.cpp` | Rebuilds content blocks from SSE events, keeps thinking signatures, strict tool-input parsing |
| `src/agent.cpp` | Agent loop, retries with backoff, approvals, Ctrl-C handling, usage line |
| `src/feedback.cpp` | Syntax checks after edits, workspace change reports, stale-read and repeat-failure notes |
| `src/tools.cpp` | `read_file`, `write_file`, `edit_file`, `bash` (own process group, timeout, output clipping) |
| `src/rpc.cpp` | Child processes + newline-delimited JSON-RPC peer (shared by MCP and ACP) |
| `src/mcp.cpp` | MCP client: config, stdio + Streamable HTTP, dual-version lifecycle, tool bridging |
| `src/acp_agent.cpp` | `ax acp`: ACP agent (sessions, streaming updates, permissions, modes, config options) |
| `src/acp_client.cpp` | `ax -a`: ACP client (launchers, auth, permissions, fs, plans, usage) |
| `src/term_ui.cpp` | Terminal frontend |

Request defaults: `claude-opus-5-5`, adaptive thinking (summaries shown dimmed), effort `high`,
streaming with `eager_input_streaming` tools, automatic prompt caching, server-side refusal fallbacks.

## Build

```
cmake -S . -B build && cmake --build build -j
./build/ax_tests
```

Sanitizers: `cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DAX_SANITIZE=ON`.

## Auth

`ANTHROPIC_API_KEY`, or `ANTHROPIC_AUTH_TOKEN` for an OAuth token. `ANTHROPIC_BASE_URL` overrides the endpoint.
