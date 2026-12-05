# gx

A fast, minimal coding agent in C++20. One ~1.3 MB binary, no runtime, one dependency (libcurl).
Speaks MCP (client) and ACP (both directions). Roadmap: [SPEC.md](SPEC.md).

```
gx "add a --json flag to the CLI and update the tests"
gx                      # interactive session, with the provider you have set up (see Providers)
gx login                # sign in with ChatGPT; then: gx -p codex
gx -p vercel -m spacexai/grok-4.7 "..."   # Vercel AI Gateway; also openai, xai, opencode, anthropic
gx -y -e xhigh "..."    # no approval prompts, higher effort
gx -a claude            # drive Claude Code over ACP with your Claude subscription
gx -a codex             # ... Codex with your ChatGPT plan; also grok, opencode, gemini, fx
gx agents               # which ACP agents are installed
gx mcp                  # connect configured MCP servers and list their tools
gx acp                  # run gx itself as an ACP agent (Zed, the gx app, ...)
```

### Providers

There are two ways to use a model:

**gx is the agent** (`-p`, or `GX_PROVIDER`). Everything below works: gx's tools, feedback, approvals and compaction.

| `-p` | Sign-in | Default model |
|---|---|---|
| `anthropic` | `ANTHROPIC_API_KEY` | `claude-opus-5-5` |
| `chatgpt` (or `codex`) | `gx login`, with your ChatGPT plan | `gpt-6.2-sol` |
| `openai` | `OPENAI_API_KEY` | `gpt-6.2-sol` |
| `vercel` | `AI_GATEWAY_API_KEY` | `openai/gpt-6.2-sol` |
| `xai` (or `grok`) | `XAI_API_KEY` | `grok-4.7` |
| `opencode`, `opencode-go` | `OPENCODE_API_KEY` | `gpt-6.2-sol`, `grok-4.7` |
| `deepseek` | `DEEPSEEK_API_KEY` | `deepseek-flash` |
| `groq` | `GROQ_API_KEY` | `openai/gpt-oss-120b` |

Without `-p`, gx uses Anthropic if it has a key, else the only other one you have set up. If there are several, it
asks you to choose rather than guess who gets your code. `gx models -p <provider>` lists models, and `-m` picks one.
Some OpenCode models use another API, which OpenCode says it translates. Its free models only work in OpenCode itself.
Each address can be changed with `<PREFIX>_BASE_URL` (such as `OPENAI_BASE_URL`), for servers with a Responses API.
Use `-e default` for models without reasoning settings.

Add compatible services and local servers in `~/.gx-cli/models.json`, or override its path with `GX_MODELS_FILE`.
Provider definitions select Anthropic Messages, OpenAI Responses, or OpenAI Chat Completions independently of the
service. They can declare authentication variables, model limits and compatibility options without rebuilding gx.
See [configuring providers](docs/providers.md) and the [example configuration](examples/models.json).

**Another agent does the work** (`-a`), with its own tools and sign-in, so no API key is needed:
`gx -a grok`, `gx -a opencode`, `gx -a codex` or `gx -a claude`.

`gx login` uses OpenAI's "Sign in with ChatGPT" for locally run apps, which is a preview and may not be open to every
account. Requests count towards your plan's limits. gx never reads Codex's own sign-in. The session is in
`~/.gx-cli/chatgpt.json`, which only you can read. `gx logout` revokes and deletes it.

### Feedback on tool results

gx tells the model what happened: edits, commands and mutating MCP calls report changed workspace files,
and changed files receive parse-only checks (C/C++ with flags from `compile_commands.json`, Python, JSON,
shell, JS, Go, Ruby, PHP). Process polling and completion notices also catch delayed file writes.
Repeated edits in one model response share a check of their final content. Each batch checks at most four
supported files with a ten-second checker budget; remaining files are reported as awaiting checks. Missing checkers,
unsupported types, timeouts and stale results are explicit. Repeated skip explanations are suppressed.
Sensitive and outside-workspace paths are excluded from automatic checking.

Compiler, CMake and CTest output produces a separate verification note, including changes from the previous
identical command. Notes share a 6 KB batch budget. A bounded ledger retains the latest 32 checks across
compaction and saved-session resume; resumed evidence is marked stale. Changes invalidate related evidence,
and a skipped check does not clear an earlier failure. Syntax success only covers parsing.

File identity includes change time and inode, and replacement checks compare a SHA-256 fingerprint of the
bytes the model read immediately before writing. Unsafe compiler flags and git settings are not used.
`--no-feedback` disables checking and notes while retaining overwrite protection. See [SPEC.md](SPEC.md)
and the [paired feedback benchmark](benchmarks/README.md).

### Long-running and interactive commands

A command still running when `bash` stops waiting (2 minutes by default) isn't killed. It becomes a numbered
process that the model can check, wait for, type into or stop with the `process` tool. With `tty`, a command runs
in a real terminal, for REPLs, debuggers and prompts. Starting one and everything typed into it needs approval,
shown with the process and the last line it printed. Full-screen programs aren't supported.

Long output is saved to a file the model can search. `/ps` lists processes and `/stop <id>` stops one. Processes
stop, and their logs are deleted, when gx exits or on `/clear`.

### Undo

gx saves your project's files before and after anything that may change them, including commands and MCP tools, and
before each prompt, so changes you make yourself are saved too. It needs git, but not a git repository.

```
gx undo                 # undo the file changes of the last turn; repeat to go further back
gx redo                 # take that back
gx restore              # list every saved state, with what came before it
gx restore <id>         # put all files back as they were then. It asks first, unless you add -y
```

`/undo`, `/redo` and `/restore` do the same in a conversation, also with `gx -a`, where files are only saved before
and after each turn. The model is told with your next message; the conversation itself doesn't change (see `/fork`).

- **Undoing never loses anything that was saved.** It saves the current files first, so it can be undone too.
- Undo only changes the files that turn changed. A file that has changed again since is left alone, and listed.
- Your own repository is never written: not its index, commits, branches or hooks. If git commands moved or
  deleted branches, tags or the latest stash, gx says where they were, but leaves them as they are.
- If the project's root has changed since the last turn from this folder, for example because its `.git` was deleted, these
  commands use that turn's saves, and say so. After another turn that changes files, go to the old root to use them.
- Files are saved and put back exactly, with their permissions. The project's git attributes and filters aren't used.

**It can't undo everything:**

- Anything outside the project: a `git push`, a database, a deployment, or files elsewhere on your computer.
- Ignored folders (such as `node_modules` and `build`), files over 50 MB, ignored files over 5 MB, files that can't be
  read, empty folders and `.git` itself. In a folder without git, common dependency folders are left out too.
  `gx restore` lists what the last save left out.
- States between two saves, such as a file that a command creates and then deletes. With `gx -a`, that is a whole turn.
- Nothing is saved for your home folder or a folder that contains it, or for projects over 100,000 files or 2 GB. If
  files can't be saved, gx warns you and carries on.

They are in `~/.gx-cli/undo`, which only you can use. **This includes ignored files such as `.env`**, so they hold another
copy of any secrets in them. They aren't encrypted. You can delete that folder while gx isn't running, or use `--no-undo` to save nothing.

**Saves are limited, so they can't keep growing.** Your project folder doesn't grow at all. gx packs its saves, so small
changes take up little space, and drops the oldest when they reach a limit:

| | Default | To change it |
|---|---|---|
| Age | 30 days | `GX_UNDO_DAYS=7` |
| All projects together | 5 GB | `GX_UNDO_GB=2` |
| Each project | a fifth of that, 1 GB | |

- **Dropped saves are gone for good**: they can't be undone or restored, but your current files aren't affected.
- Turns are dropped whole, and the last 5 always stay, along with the save before them. If those alone are over a limit,
  it is exceeded until they can be dropped. Saves made outside turns count towards the 5.
- A project's saves are deleted if they haven't been used for 30 days. If all projects are over their limit, the least
  recently used go first, but never any used in the last day, or the current project's.
- This happens in the background and makes way for new saves. If a project reaches twice its limit, it has to finish
  first, so gx may pause. Sizes can be above a limit until then, and for a short time while it packs.
- With less than 1 GB of disk space left, gx warns you and stops saving by itself. Undo still works if there is room to
  save the current files.

`gx restore` shows how much space they use.

### Messages while gx works

While gx works, there is a message box at the bottom of the terminal, also with `gx -a`:

- **Enter** queues a message. The model gets it after its current tool calls, or as the next prompt if it has finished.
- **Ctrl-S** (or Ctrl-Enter, in terminals that tell it apart) sends what is queued, and what you have typed, now. A reply
  is interrupted, and the model is told what you had seen of it. A command keeps running in the background. Tool
  calls that haven't started are skipped. An MCP call or file change finishes first.
- **Up** takes queued messages back to edit them. End a line with `\` to continue it; pasted lines stay together.
- **Ctrl-C** stops, and sends nothing. What you had queued goes back in the box, as it does after an error.

Commands such as `/compact` wait until the turn ends. The box closes while gx asks for approval, so nothing typed in
it can be an answer. With `gx -a`, messages always wait for the turn to end, because agents can't take one during it.
Ctrl-S cancels the turn, so what happens to a running command is up to the agent. Windows smaller than
30x8 and `TERM=dumb` have no box; what you type there waits until gx has finished.

### Saved conversations

```
gx -c "now add tests"   # continue the last conversation in this folder (or just: gx -c)
gx -r                   # choose one from this folder; v1, v2, ... show one first
gx --session <id>       # continue this one

gx sessions             # list this folder's conversations (--all for every folder)
gx sessions <id>        # show one, with its turns numbered; <id>:2-5 shows only those turns

gx --session <id> --fork --at 3             # continue a copy of its first 3 turns (also with -c and -r)
gx --attach <id>:2-5 "do the same here"     # give the model part of a past conversation (can be repeated)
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
and tools; only the model and effort can be changed, with `-m` and `-e`. If gx was killed while a tool ran, the model
is told that the outcome is unknown, and gx never runs the call again by itself. Approvals aren't kept, files must be
read again before they are replaced, and processes don't carry over. Switching with `/resume` or `/fork` stops them.

**Showing** one includes every turn, even those that were compacted, but not ones that were refused or rejected.

**Forking** never changes the original. The copy has exactly what the model had at that point, even if it was
compacted later. Files aren't changed back, and the model is told that.

**Attaching** works for conversations from any folder or provider, and gx warns you if it will be sent to a different
provider. The model gets prompts, replies and the names of tool calls, as background and not as instructions, but no
tool output. Each can be up to about 60 KB, and 120 KB in all. A long one keeps its first turn and its latest ones, and
gx says which are left out. Attachments are saved as part of the new conversation.

They are in `~/.gx-cli/sessions`, readable only by you. They aren't encrypted and can hold anything the model saw,
including secrets. gx never deletes them, but you can; use `--no-save` to keep a conversation from being saved.
Conversations with `gx acp` and `gx -a` aren't saved.

### Project instructions

gx reads `~/.gx-cli/AGENTS.md`, then `AGENTS.md` (or `CLAUDE.md` in a folder without one) from the repository root
down to the current folder. Deeper ones load when the model first reads or edits a file there (not through bash).
Files that lead outside the project or to secrets are skipped. `--no-instructions` turns this off.

### Safety

- Commands that only read run without asking, also when joined with `|`, `;`, `&&`, `||` or newlines, as long as every part
  only reads. Output can be sent to `/dev/null`, but not to a file. `sed` runs only to choose lines (`sed -n '10,20p'`).
  `cd` runs only with the full path of this folder. Anything gx doesn't recognize asks.
- Approvals show the whole command, diff or MCP input, with control characters made visible.
- "Always" lasts until gx exits. For commands, it remembers the exact command (any arguments only for `git add` and
  `git commit`). For `write_file` or `edit_file`, it covers that tool on ordinary files in this folder. Files outside it
  (after following links), hidden files and folders (such as `.git` and `.mcp.json`), files that usually hold secrets and
  hard-linked files still ask each time. So does every write if gx runs in your home folder or one that contains it.
  For other tools, such as MCP tools, it covers all calls to that tool, except in the gx app (next).
- In the gx app, reading pages, the console and network requests, screenshots and listing terminals don't ask. One "always" covers
  opening pages, clicking and typing in its browser. Running JavaScript, reading a terminal and each computer-use tool
  have their own. For anything that runs commands it covers only that exact call, and typing into a terminal always asks.
- Reading outside the workspace, or files like `.env`, private keys and saved conversations, asks first. Downloaded source in
  `~/.cargo/registry/src`, `~/.rustup/toolchains` and `~/go/pkg/mod` doesn't, except for such files. Commands aren't sandboxed:
  a recursive search can still show a secret file it wasn't given by name.
- Commands, MCP servers and syntax checks don't get the providers' API keys (`ANTHROPIC_API_KEY`, `ANTHROPIC_AUTH_TOKEN`,
  `OPENAI_API_KEY`, `AI_GATEWAY_API_KEY`, `XAI_API_KEY`, `OPENCODE_API_KEY`, `DEEPSEEK_API_KEY`, `GROQ_API_KEY`, and
  credential variables named by custom providers). To pass some on, for example for tests that
  need one, name them before starting gx: `GX_PASS_KEYS=OPENAI_API_KEY,XAI_API_KEY`. To give one to a single MCP server,
  set it in that server's `env`. Agents run with `gx -a` still get them all. This prevents accidental leaks, but doesn't
  stop a command that looks for keys: it can read files and the environment gx started with (`ps eww` on macOS).
  Other variables, such as `GITHUB_TOKEN`, are passed on.
- Token use, with any provider: each turn ends with its request count and how much of its input came from the prompt
  cache. gx warns when a request misses a cache it should have hit, and before a model or effort change makes the next
  one miss. `~/.gx-cli/usage.jsonl` records token counts, request bytes, elapsed milliseconds, and cache and preview
  settings. Set `GX_USAGE_LOG` to another file, or to `off`. ACP clients get the token counts with each prompt's response.
- Prompt caching follows a catalog of providers and models (`src/catalog.cpp`), since each one asks for it
  differently: Claude gets `cache_control`, OpenAI and xAI a cache key, OpenAI's GPT-5.6 and later
  `prompt_cache_options`, Claude through the Vercel gateway `caching: "auto"` with `x-session-affinity`, and OpenCode
  its session header. `GX_CACHE_RETENTION` sets how long entries last: `short` (each provider's default),
  `long` (Claude 1 hour, OpenAI 12 or 24 hours, at a higher write price; dropped with a note if a model refuses it) or
  `none`.
- Changing the effort (`-e` when continuing a conversation, or from an ACP client) doesn't restart the cache on
  models that take it in the conversation: Claude Opus 5.5, Sonnet 5.5, Haiku 5.5, Opus 5, Fable and Mythos 5.1/5.2
  (per-message effort), and OpenAI's GPT-6 models with an API key (`configuration_update`). Others warn once.
- While gx waits for you, it refreshes Claude's prompt cache shortly before the entry expires by sending the last
  request again with no output, for up to 30 minutes, as long as that saves more on average than it costs (it
  assumes a 15% chance you're back before the entry expires, and needs a saving of at least $0.05, so it only runs
  for long conversations). Refreshes are counted in the usage totals and logged as `"kind": "warm"`.
  `GX_CACHE_WARMING=off` turns it off.
- Older tool results fold (after caveman's aged-output compaction): before a request, results older than the last
  four, of 1,000 bytes or more, shrink to their first two lines, up to 16 lines that mention errors, warnings or test
  totals, and their last three, with the whole result saved to a file named in it until gx exits. A `read_file`
  result folds to a note to read the file again. It happens when the prompt cache has expired (or there is none) and
  that saves 2,500 tokens per request, or, with the cache warm, when the tokens saved over the next requests clearly
  outweigh rewriting the cache from the first folded result (12+ results, 10,000+ tokens, at most every 18
  requests). Folded results never change again, so they stay cached. `GX_FOLD_RESULTS=off` turns it off.
- Automatic compaction starts at 50% of the model's context window, or at 150,000 tokens if the window isn't known.
  `--compact-at` or `GX_COMPACT_AT` changes it: a share such as `70%`, or a number of tokens such as `300000` (kept
  under 95% of a known window). The window comes from `GX_CONTEXT_WINDOW`, else `models.json` or the catalog, else a
  "too long" error that states it, so gx compacts before reaching it again.
- Everything a tool shows the model is sent again with every later request, so results are kept short: `read_file`
  shows 600 lines (or 40,000 characters) unless asked for more, command output loses color codes and progress redraws,
  runs of identical lines become one line and a count, output over 10,000 characters keeps its start, its end and
  the lines between that mention errors or warnings, with the rest in a log file, and lines the model already read from a file that hasn't changed since aren't
  shown again (asking twice in a row shows them).
- Set `GX_TOOL_PREVIEWS=on` to preview large build logs with recognized compiler, CMake, or CTest diagnostics
  and large MCP text results containing uniform JSON rows. The result points to the retained output for exact reads
  or searches while GX is running. A bash call can set `preview: false` to request the usual output window.
- `write_file` won't replace a file unless the model has read all of its current content, even with `--no-feedback`.
  After compaction it has to read it again.
- Writes replace the file in one step where possible. If one fails (a full disk, for example), gx says so and keeps the old content.
- gx marks its own notes and instruction files with a random code for each session, so a file or command output
  can't pass itself off as them.

### Scripts

`gx "prompt"` exits 0 only if the turn finished, 130 if interrupted, and 1 otherwise (API error, refusal, denied
tool call, a limit, or a reply that was cut off). `--max-turns <n>` stops after n model requests.

### MCP servers

`~/.gx-cli/mcp.json` (user) and `./.mcp.json` (project, asks for trust once per folder), in the usual format:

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

The model doesn't get every tool's definition with every request. It has one small tool, `mcp`, that finds, describes
and calls the others, and a list of your servers with as much about their tools as fits in about 8 KB: all of the
definitions if they are small, and otherwise what each tool does, their names, or how many there are.

Search sends up to two matching definitions, with short descriptions for more candidates. The `describe`
action returns the full definition of a named tool, including definitions too large for a search result.

- Approvals, "always", undo and history are always about the real tool and its input, never about `mcp`.
- The model must have seen a tool's current definition before it can call it, also after compaction or resuming. So a
  tool that has changed can't run as if it hadn't. If it hasn't seen it, gx sends it instead of running the call.
- Slow servers don't hold up the first reply by more than a second. Searching, or using one of their tools, waits for them.
- If a result has over 12,000 bytes of text in all, it is shortened. All of its text, up to 16 MB, is saved to one private
  file that the model can search, and that is deleted on exit. Only the latest 20 of these files are kept.
- A resumed conversation that started with any MCP server can use tools added or changed since. Conversations from
  before this keep the tools they started with.

The same servers are passed to ACP agents in `gx -a` mode.

### Team mode

Off by default. With `--team` (or `GX_TEAM=on`, or `"enabled": true` in a `team.json`), the model becomes an
orchestrator: it can split work into tasks and run them in parallel child agents, each in a role whose provider, model
and tools you choose. `--no-team` and `GX_TEAM=off` win over the files.

There are two built-in roles. `orchestrator` is the main session: it plans, delegates, reviews what the children did,
runs builds and tests, and reports to you. `worker` implements one task, and by default uses the orchestrator's model.
Add your own roles in `~/.gx-cli/team.json` (or `GX_TEAM_FILE`) and `./.gx-cli/team.json` (project, asks for trust once
per folder, like `.mcp.json`). A project role replaces a user role of the same name as a whole.

```json
{
  "enabled": true,
  "maxParallel": 4,
  "roles": {
    "orchestrator": {"provider": "anthropic", "model": "claude-fable-5-2"},
    "worker":       {"provider": "deepseek", "model": "deepseek-flash", "effort": "low"},
    "reviewer": {"description": "Reviews a finished change for bugs. Use after workers finish.",
                 "tools": ["read_file", "bash"], "instructionsFile": "roles/reviewer.md", "maxTurns": 12}
  }
}
```

The model IDs are examples. A role takes `description` (required for your own roles), `provider`, `model`, `effort`,
`tools` (from `read_file`, `write_file`, `edit_file`, `bash`; default `read_file`), `instructions` or
`instructionsFile`, and `maxTurns` (default 40). The orchestrator takes only `provider`, `model` and `effort`, and only
when `-p` and `-m` aren't given. Every role's provider is checked at startup. `gx team` and `/team` list the roles and
the model each one uses; `/team on` and `/team off` apply from the next conversation (`/clear` starts one).

- A task that may change files lists them (or folders). Tasks in one group can't share files, and a child can't write
  anything else, even with `-y`. Children's shell commands may only read: the orchestrator builds and tests afterwards.
- Children start with a fresh context: the task's brief, the group's contract and their role's instructions. They
  never get `task`, `process`, `wake` or MCP tools.
- Their approvals are asked one at a time and name the task, role and model. Ctrl-C stops the whole group.
- `task` waits for the whole group, then returns each child's report (at most 6000 bytes each). `/undo` undoes
  everything the group changed, and the orchestrator gets the usual change notes.
- Children's tokens count towards the turn and `/usage`; each line in `usage.jsonl` says which `role` made it.
- Not yet: background groups that let you keep talking while they run, and team mode in `gx acp`. See
  [the design](docs/subagents.md).

### ACP

- **Agent** (`gx acp`): add it to the gx desktop app with `~/.gx/agents.json`:
  `{"agents": {"gx-cli": {"label": "gx CLI", "command": "~/.local/bin/gx", "args": ["acp"]}}}`. Apps that can open a
  terminal for it, such as that one, offer "Sign in with ChatGPT" if no provider is set up.
  In Zed, add an `agent_servers` entry with the same command. Modes `ask`/`yolo`; model and effort as config options.
  At startup it loads your login shell's environment, so tools like `npm` are found even when the editor was
  started from the Dock; variables set by the editor win. If the editor sets any provider's key or address,
  none are taken from the shell.
- **Client** (`gx -a <id>`): built-ins `claude`, `codex`, `gemini`, `fx`, `grok`, `opencode`, plus any agent in
  `~/.gx-cli/agents.json` or `~/.gx/agents.json`. Handles sign-in, permission prompts, file reads/writes, plans,
  `/mode` and `/model`.

## Numbers (Apple Silicon, release build)

| | gx |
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
| `src/provider.cpp` | The providers, how gx chooses one, and `gx models` |
| `src/session.cpp` | Saved conversations: an append-only log, with locking and crash recovery |
| `src/history.cpp` | Shows saved conversations, and turns them into reference for the model |
| `src/chatgpt.cpp` | Sign in with ChatGPT: PKCE, ID token checks, saved session and refresh |
| `src/agent.cpp` | Agent loop, retries with backoff, approvals, Ctrl-C handling, usage line |
| `src/roles.cpp` | Team mode: built-in roles, `team.json`, and the configuration each child runs with |
| `src/task_group.cpp` | The `task` tool: checks a group, runs child agents in parallel, enforces their limits |
| `src/feedback.cpp` | Syntax checks after edits, workspace change reports, stale-read notes, the `write_file` guard |
| `src/instructions.cpp` | Finds and loads `AGENTS.md` files |
| `src/login_env.cpp` | Loads the login shell's environment for `gx acp` |
| `src/process.cpp` | `bash` and `process`: long-running commands, terminals, saved output |
| `src/tools.cpp` | `read_file`, `write_file`, `edit_file`, and the approval rules for all tools |
| `src/rpc.cpp` | Child processes + newline-delimited JSON-RPC peer (shared by MCP and ACP) |
| `src/mcp_catalog.cpp` | What the model is told about MCP tools: the list, search and definitions |
| `src/mcp.cpp` | MCP client: config, stdio + Streamable HTTP, dual-version lifecycle, tool bridging |
| `src/acp_agent.cpp` | `gx acp`: ACP agent (sessions, streaming updates, permissions, modes, config options) |
| `src/acp_client.cpp` | `gx -a`: ACP client (launchers, auth, permissions, fs, plans, usage) |
| `src/term_ui.cpp` | Terminal frontend |
| `src/undo.cpp` | Saves the project's files around changes, and puts them back |
| `src/composer.cpp` | The message box: queueing messages, or sending them at once, while gx works |

Claude API defaults: `claude-opus-5-5`, adaptive thinking (summaries shown dimmed), effort `high`,
streaming with `eager_input_streaming` tools, automatic prompt caching, server-side refusal fallbacks.

## Build

```
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure
```

To use `gx` from any folder, install it in a folder on your `PATH`. Run this again after each build to update it:

```
cmake --install build --prefix ~/.local --strip    # ~/.local/bin/gx
```

gx keeps its files in `~/.gx-cli`, apart from the gx desktop app's, which are in `~/.gx`. All this command reads from
there is `~/.gx/agents.json`. Its settings start with `GX_`.

Sanitizers: `cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DAX_SANITIZE=ON`.

## Auth

See Providers. `ANTHROPIC_AUTH_TOKEN` can be used instead of `ANTHROPIC_API_KEY`, for an OAuth token.
