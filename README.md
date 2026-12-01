# ax

A fast, minimal coding agent in C++20. One ~1.3 MB binary, no runtime, one dependency (libcurl).
Speaks MCP (client) and ACP (both directions). Roadmap: [SPEC.md](SPEC.md).

```
ax "add a --json flag to the CLI and update the tests"
ax                      # interactive session, with the provider you have set up (see Providers)
ax login                # sign in with ChatGPT; then: ax -p codex
ax -p vercel -m spacexai/grok-4.7 "..."   # Vercel AI Gateway; also openai, xai, opencode, anthropic
ax -y -e xhigh "..."    # no approval prompts, higher effort
ax -a claude            # drive Claude Code over ACP with your Claude subscription
ax -a codex             # ... Codex with your ChatGPT plan; also grok, opencode, gemini, fx
ax agents               # which ACP agents are installed
ax mcp                  # connect configured MCP servers and list their tools
ax acp                  # run ax itself as an ACP agent (Zed, gx, ...)
```

### Providers

There are two ways to use a model:

**ax is the agent** (`-p`, or `AX_PROVIDER`). Everything below works: ax's tools, feedback, approvals and compaction.

| `-p` | Sign-in | Default model |
|---|---|---|
| `anthropic` | `ANTHROPIC_API_KEY` | `claude-opus-5-5` |
| `chatgpt` (or `codex`) | `ax login`, with your ChatGPT plan | `gpt-6.2-sol` |
| `openai` | `OPENAI_API_KEY` | `gpt-6.2-sol` |
| `vercel` | `AI_GATEWAY_API_KEY` | `openai/gpt-6.2-sol` |
| `xai` (or `grok`) | `XAI_API_KEY` | `grok-4.7` |
| `opencode`, `opencode-go` | `OPENCODE_API_KEY` | `gpt-6.2-sol`, `grok-4.7` |

Without `-p`, ax uses Anthropic if it has a key, else the only other one you have set up. If there are several, it
asks you to choose rather than guess who gets your code. `ax models -p <provider>` lists models, and `-m` picks one.
Some OpenCode models use another API, which OpenCode says it translates. Its free models only work in OpenCode itself.
Each address can be changed with `<PREFIX>_BASE_URL` (such as `OPENAI_BASE_URL`), for servers with a Responses API.
Use `-e default` for models without reasoning settings.

**Another agent does the work** (`-a`), with its own tools and sign-in, so no API key is needed:
`ax -a grok`, `ax -a opencode`, `ax -a codex` or `ax -a claude`.

`ax login` uses OpenAI's "Sign in with ChatGPT" for locally run apps, which is a preview and may not be open to every
account. Requests count towards your plan's limits. ax never reads Codex's own sign-in. The session is in
`~/.ax/chatgpt.json`, which only you can read. `ax logout` revokes and deletes it.

### Feedback on tool results

ax tells the model what happened instead of making it look: after an edit it runs a parse-only syntax
check of that file (C/C++ with flags from `compile_commands.json`, Python, JSON, shell, JS, Go, Ruby, PHP);
after a command it lists the tracked or unignored files that changed while it ran, or says once why it can't;
and it warns when a file the model read changed outside its tools. Checks only parse, and unsafe compiler flags and git settings from the project are not used.
`--no-feedback` turns this off. See "What makes ax different" in [SPEC.md](SPEC.md).

### Long-running and interactive commands

A command still running when `bash` stops waiting (2 minutes by default) isn't killed. It becomes a numbered
process that the model can check, wait for, type into or stop with the `process` tool. With `tty`, a command runs
in a real terminal, for REPLs, debuggers and prompts. Starting one and everything typed into it needs approval,
shown with the process and the last line it printed. Full-screen programs aren't supported.

Long output is saved to a file the model can search. `/ps` lists processes and `/stop <id>` stops one. Processes
stop, and their logs are deleted, when ax exits or on `/clear`.

### Saved conversations

```
ax -c "now add tests"   # continue the last conversation in this folder (or just: ax -c)
ax -r                   # choose one from this folder; v1, v2, ... show one first
ax --session <id>       # continue this one

ax sessions             # list this folder's conversations (--all for every folder)
ax sessions <id>        # show one, with its turns numbered; <id>:2-5 shows only those turns

ax --session <id> --fork --at 3             # continue a copy of its first 3 turns (also with -c and -r)
ax --attach <id>:2-5 "do the same here"     # give the model part of a past conversation (can be repeated)
```

In an interactive session, `<chat>` is an id or a number from the last `/history`:

| | |
|---|---|
| `/history [all]` | list this folder's conversations, or every folder's |
| `/show [<chat>]` | show this conversation or another one |
| `/resume [<chat>]` | switch to another conversation from this folder |
| `/fork [<n>]` | switch to a copy of this conversation, or of its first `n` turns |
| `/attach <chat>` | attach a past conversation to your next message. `/attach` lists them, `/detach` removes them |

Conversations are saved as they happen, so they survive a crash. They keep their provider, model, effort, system prompt
and tools; only the model and effort can be changed, with `-m` and `-e`. If ax was killed while a tool ran, the model
is told that the outcome is unknown, and ax never runs the call again by itself. Approvals aren't kept, files must be
read again before they are replaced, and processes don't carry over. Switching with `/resume` or `/fork` stops them.

**Showing** one includes every turn, even those that were compacted, but not ones that were refused or rejected.

**Forking** never changes the original. The copy has exactly what the model had at that point, even if it was
compacted later. Files aren't changed back, and the model is told that.

**Attaching** works for conversations from any folder or provider, and ax warns you if it will be sent to a different
provider. The model gets prompts, replies and the names of tool calls, as background and not as instructions, but no
tool output. Each can be up to about 60 KB, and 120 KB in all. A long one keeps its first turn and its latest ones, and
ax says which are left out. Attachments are saved as part of the new conversation.

They are in `~/.ax/sessions`, readable only by you. They aren't encrypted and can hold anything the model saw,
including secrets. ax never deletes them, but you can; use `--no-save` to keep a conversation from being saved.
Conversations with `ax acp` and `ax -a` aren't saved.

### Project instructions

ax reads `~/.ax/AGENTS.md`, then `AGENTS.md` (or `CLAUDE.md` in a folder without one) from the repository root
down to the current folder. Deeper ones load when the model first reads or edits a file there (not through bash).
Files that lead outside the project or to secrets are skipped. `--no-instructions` turns this off.

### Safety

- Approvals show the whole command, diff or MCP input, with control characters made visible.
- "Always" lasts until ax exits. For commands, it remembers the exact command (any arguments only for `git add` and
  `git commit`). For `write_file` or `edit_file`, it covers that tool on ordinary files in this folder. Files outside it
  (after following links), hidden files and folders (such as `.git` and `.mcp.json`), files that usually hold secrets and
  hard-linked files still ask each time. So does every write if ax runs in your home folder or one that contains it.
  For other tools, such as MCP tools, it covers all calls to that tool.
- Reading outside the workspace, or files like `.env`, private keys and saved conversations, asks first. Commands aren't sandboxed:
  a recursive search can still show a secret file it wasn't given by name.
- Commands, MCP servers and syntax checks don't get the providers' API keys (`ANTHROPIC_API_KEY`, `ANTHROPIC_AUTH_TOKEN`,
  `OPENAI_API_KEY`, `AI_GATEWAY_API_KEY`, `XAI_API_KEY`, `OPENCODE_API_KEY`). To pass some on, for example for tests that
  need one, name them before starting ax: `AX_PASS_KEYS=OPENAI_API_KEY,XAI_API_KEY`. To give one to a single MCP server,
  set it in that server's `env`. Agents run with `ax -a` still get them all. This prevents accidental leaks, but doesn't
  stop a command that looks for keys: it can read files and the environment ax started with (`ps eww` on macOS).
  Other variables, such as `GITHUB_TOKEN`, are passed on.
- `write_file` won't replace a file unless the model has read all of its current content, even with `--no-feedback`.
  After compaction it has to read it again.
- Writes replace the file in one step where possible. If one fails (a full disk, for example), ax says so and keeps the old content.
- ax marks its own notes and instruction files with a random code for each session, so a file or command output
  can't pass itself off as them.

### Scripts

`ax "prompt"` exits 0 only if the turn finished, 130 if interrupted, and 1 otherwise (API error, refusal, denied
tool call, a limit, or a reply that was cut off). `--max-turns <n>` stops after n model requests.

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
  At startup it loads your login shell's environment, so tools like `npm` are found even when the editor was
  started from the Dock; variables set by the editor win. If the editor sets any provider's key or address,
  none are taken from the shell.
- **Client** (`ax -a <id>`): built-ins `claude`, `codex`, `gemini`, `fx`, `grok`, `opencode`, plus any agent in
  `~/.ax/agents.json` or `~/.gx/agents.json`. Handles sign-in, permission prompts, file reads/writes, plans,
  `/mode` and `/model`.

## Numbers (Apple Silicon, release build)

| | ax |
|---|---|
| Binary (stripped) | ~1.3 MB |
| Cold start (`--version`) | ~2.4 ms |
| Peak memory, full tool loop | ~3 MB footprint, ~8.5 MB RSS |
| Dependencies | libcurl (system) |

## What's inside

| File | What it does |
|---|---|
| `src/json.cpp` | JSON parser/serializer, ordered keys (prompt cache stays byte-stable), UTF-8 sanitizing |
| `src/http.cpp` | libcurl streaming POST on one reused handle (warm TLS), SSE parser |
| `src/stream.cpp` | Rebuilds content blocks from SSE events, keeps thinking signatures, strict tool-input parsing |
| `src/responses.cpp` | The Responses API: converts requests and history (its replies are parsed in `stream.cpp`) |
| `src/provider.cpp` | The providers, how ax chooses one, and `ax models` |
| `src/session.cpp` | Saved conversations: an append-only log, with locking and crash recovery |
| `src/history.cpp` | Shows saved conversations, and turns them into reference for the model |
| `src/chatgpt.cpp` | Sign in with ChatGPT: PKCE, ID token checks, saved session and refresh |
| `src/agent.cpp` | Agent loop, retries with backoff, approvals, Ctrl-C handling, usage line |
| `src/feedback.cpp` | Syntax checks after edits, workspace change reports, stale-read notes, the `write_file` guard |
| `src/instructions.cpp` | Finds and loads `AGENTS.md` files |
| `src/login_env.cpp` | Loads the login shell's environment for `ax acp` |
| `src/process.cpp` | `bash` and `process`: long-running commands, terminals, saved output |
| `src/tools.cpp` | `read_file`, `write_file`, `edit_file`, and the approval rules for all tools |
| `src/rpc.cpp` | Child processes + newline-delimited JSON-RPC peer (shared by MCP and ACP) |
| `src/mcp.cpp` | MCP client: config, stdio + Streamable HTTP, dual-version lifecycle, tool bridging |
| `src/acp_agent.cpp` | `ax acp`: ACP agent (sessions, streaming updates, permissions, modes, config options) |
| `src/acp_client.cpp` | `ax -a`: ACP client (launchers, auth, permissions, fs, plans, usage) |
| `src/term_ui.cpp` | Terminal frontend |

Claude API defaults: `claude-opus-5-5`, adaptive thinking (summaries shown dimmed), effort `high`,
streaming with `eager_input_streaming` tools, automatic prompt caching, server-side refusal fallbacks.

## Build

```
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure
```

Sanitizers: `cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DAX_SANITIZE=ON`.

## Auth

See Providers. `ANTHROPIC_AUTH_TOKEN` can be used instead of `ANTHROPIC_API_KEY`, for an OAuth token.
