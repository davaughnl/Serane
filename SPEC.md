# ax — spec and roadmap

The goal: the most capable coding-agent harness you can fit in one small native binary.
Everything Claude Code, Codex, fx and opencode do that matters, at a fraction of the
size, memory and startup cost — and measurable, so every claim has a benchmark behind it.

Status legend: `[x]` done · `[~]` in progress · `[ ]` todo. Items are ordered by priority
inside each phase; phases are roughly in build order.

---

## Budgets (enforced in CI once Phase 2 lands)

| Metric | Budget | Today |
|---|---|---|
| Binary size, stripped, macOS arm64 | **< 3 MB** (stretch: < 1 MB) | ~0.70 MB |
| Cold start (`ax --version`) | < 5 ms | ~2.4 ms |
| Peak RSS, 50-turn session | < 20 MB | ~8.5 MB (short session) |
| Runtime dependencies | libcurl + libc++ only | ✓ |
| Idle CPU while waiting on the model | 0% (no polling loops) | ✓ |

Rules that follow from the budgets:
- No scripting runtime, no embedded JS/Python, no regex engine heavier than needed.
- Optional heavy features (tree-sitter grammars, TLS fallback, image decoding) compile in
  behind CMake options, so the default binary stays small.
- Anything that touches the request body must keep it byte-stable between turns
  (ordered JSON, fixed tool list per conversation) so prompt caching keeps hitting.

---

## What makes ax different: the harness tells the model what happened

Other harnesses act and then make the model look around to find out what happened: re-read files, re-run
builds, scroll through logs, retry. ax watches the workspace natively and puts the answer in the tool result,
so the model spends fewer turns and tokens. This, not feature count, is ax's pitch.

Rules for everything in this section:
- **Append only.** Notes are added to the tool result being returned; history is never rewritten, so the
  prompt cache keeps hitting.
- **Short and factual.** Every note is capped in size and quotes real paths, lines and output.
- **Never on the critical path by surprise.** Deterministic code first; anything slow is bounded by a timeout.
- **Nothing the workspace supplies may run.** Automatic checks only *parse* code. Compiler flags from project
  files go through an exact allowlist (no `@file` values), file paths can't be read as options, and ax's own
  git calls switch off fsmonitor, hooks, index writes and network. Checkers come from the user's `PATH`.
  Each known way around this has a regression test (`test_feedback_safety`).
- **Claim only what was checked.** Notes say what ax compared; when it can't compare, it makes no claim.
- `--no-feedback` turns the whole layer off.

### Feedback layer (deterministic, no model)
- [x] **F1 — Edits report syntax errors.** After `write_file` / `edit_file`, a parse-only check of that file
      runs and its errors are appended: C/C++ via `-fsyntax-only` with include/define flags from
      `compile_commands.json`, Python (`ast.parse`), JSON (built-in parser), shell (`bash -n`), JS
      (`node --check`), Go (`gofmt -e`), Ruby (`ruby -c`), PHP (`php -l`). 10 s timeout. Missing toolchain
      or no compile database → silently skipped. Files without a database entry (headers, new files) borrow
      a neighbour's flags, and the note says the result may be wrong.
- [x] **F2 — Change report after commands.** Every non-read-only `bash` call is bracketed by a workspace
      snapshot (`git ls-files -co --exclude-standard`, or a bounded walk outside git; mtime, size, mode). The
      result lists new / modified / deleted files, flagging files the model had read. It says they changed
      *while* the command ran, since the user may be editing too; ignored files are not covered.
- [x] **F2b — Stale-read warnings.** Files the model read that change outside its own tools (the user's
      editor, a watcher) are reported on the next tool result, so it never edits a stale copy.
- [x] **F3 — Repeat-failure detection.** When a command fails again with identical output, ax compares the
      snapshot taken after the last failure with one taken before this attempt. Same → "no changes detected
      in tracked or unignored files"; different → no note; not comparable (too large, submodules, nested
      repos) → reports the repeat only. It never says a retry can't help: ax can't see ignored files,
      the network or services.
- [ ] **F4 — Structured build/test output.** Parse `file:line:col: error:` (clang, gcc, rustc, tsc, go) and
      pytest/ctest summaries; show the first N distinct errors, keep the full log behind a handle
      (`read_tool_result`), and diff against the previous run of the same command ("2 new, 3 fixed").
- [ ] **F5 — Instant checkpoints.** `clonefile()` (APFS) / reflinks (btrfs, XFS) / copy fallback:
      `checkpoint` + `rollback` tools for the model, `/rewind` for the user; later, try two approaches in two
      clones and keep the one whose tests pass.
- [ ] **F6 — Outline reads.** `read_file(outline=true)` returns signatures with line numbers (per-language
      regexes, no tree-sitter), so orienting in a repo costs a fraction of full reads.
- [ ] **F7 — Record and replay.** `ax --record` saves every request/response as JSONL; `ax replay` runs a
      recorded session against the mock API. Catches harness regressions. Recorded replies don't react to
      different notes, so replay can't measure turns or tokens saved.
- [ ] **F8 — Live benchmark.** 10–20 small tasks with a live model, with and without `--no-feedback`, several
      runs each, within an agreed budget: success rate, turns, tokens, cost, time.

### Sidecar (optional, model-assisted)
A small fast model (default `claude-haiku-5-5`; later any OpenAI-compatible local model) that the main
agent never commands. It improves tool results on its own. Off by default (`--sidecar`).

Principle: **the model decides once, code does it every time after.** The sidecar produces artifacts that
the deterministic layer then uses; it is not in the loop on every edit.

- [ ] **S1 — Project setup.** On first run in a repo (and when build files change) it reads build and CI
      files and writes `.ax/checks.json`: per-file check, build, test, and error-line format. F1 and F4 use
      it; the user can read and edit it. These commands can run project code, so the user approves the exact
      commands, and again whenever they change; folder trust alone is not enough.
- [ ] **S2 — Log triage.** When output is large and F4's parsers don't match, it returns the few lines that
      matter, quoted verbatim.
- [ ] **S3 — Circle detection.** Beyond F3's exact match: repeated edits to the same region with the same
      failing test → a short note listing what was tried.
- [ ] **S4 — Prefetch.** While a tool runs, predicts the next files to be read and prepares outlines (F6);
      used only if the model asks for them.
- [ ] **S5 — Risk review** for auto-approve mode (see Phase 4).

Sidecar rules:
- **Hints, not instructions:** output goes in a labeled `[sidecar]` block with a hard size cap, and must quote
  evidence (file:line, log lines). ax checks the quotes exist and drops notes whose quotes don't match.
- **Never blocks:** it runs alongside the tool; if not done when the tool finishes, the note goes on a later
  result or is dropped.
- **Event-triggered, not per turn:** new repo, oversized log, repeated failure, risky command. Its cost is
  shown in the usage line.
- **Read-only:** it cannot run commands or edit files.

Build order: F1–F3 → F7 → F8, then F4, S1 or F5 depending on the results; each is kept only if the live
benchmark shows it helps.

---

## Phase 0 — core (done)

- [x] Messages API streaming client (SSE), one warm TLS connection per session
- [x] Own JSON codec: ordered keys, strict parsing, UTF-8 sanitizing
- [x] Agent loop: tool use, parallel tool calls answered in one message, retries with backoff
- [x] Thinking blocks replayed unchanged (signatures kept); append-only history
- [x] Adaptive thinking + effort, eager input streaming, automatic prompt caching
- [x] Server-side refusal fallbacks; refusal rollback
- [x] Tools: `read_file`, `write_file`, `edit_file`, `bash` (own process group, timeout, clipping)
- [x] Approvals (yes / always / no / feedback), `--yolo`
- [x] Approval safety: typed-ahead and pasted input is flushed before every prompt, Enter alone never
      approves, and without a TTY approvals are denied unless `-y` (fix for a piped blank line running `rm`)
- [x] Child processes get only fds 0–2: `posix_spawn` + `POSIX_SPAWN_CLOEXEC_DEFAULT` on macOS, close-all
      after fork on Linux; empty signal mask; used for bash, MCP servers, ACP agents and login flows
- [x] Multi-line paste stays one prompt
- [x] Ctrl-C interrupts streams and commands
- [x] One-shot mode (`ax "prompt"`) and interactive REPL
- [x] Unit tests, mock-API end-to-end test, ASan/UBSan build

## Phase 1 — protocols: MCP + ACP  (core done; remaining items below)

### MCP client
- [x] Config: `.mcp.json` (project), `~/.ax/mcp.json` (user); `{"mcpServers": {...}}`, VS Code
      `{"servers": {...}}` also accepted; `${VAR}` expansion in env/headers
- [x] stdio transport: newline-delimited JSON-RPC, stderr captured, SIGTERM→SIGKILL shutdown
- [x] Dual-era lifecycle: probe `server/discover` (2026-07-28, `_meta` on every request),
      fall back to `initialize` / `notifications/initialized` (2025-11-25 and older)
- [x] Streamable HTTP: POST with `Accept: application/json, text/event-stream`, JSON or SSE
      replies, `MCP-Protocol-Version`, `Mcp-Method`/`Mcp-Name` headers, legacy `Mcp-Session-Id`
- [x] `tools/list` with pagination → tools named `mcp__<server>__<tool>`; `tools/call`
      with text/image/resource content, `structuredContent`, `isError`
- [x] Servers connect in parallel in the background; the tool list is fixed before the
      first request so the prompt cache stays valid
- [x] Approval required unless the tool is annotated `readOnlyHint`
- [ ] `/mcp` command: list servers, status, tools, stderr tail; reconnect
- [ ] Deferred tool loading (fx-style "toolbox"): only names + one-line descriptions in the
      prompt, schemas loaded on demand — keeps huge MCP servers cheap
- [ ] OAuth 2.1 for HTTP servers: protected-resource metadata, PKCE (S256), RFC 8707
      `resource`, client ID metadata documents → pre-registered → DCR, token storage
- [ ] `InputRequiredResult` (modern) / server requests (legacy): elicitation (form) and roots
- [ ] Resources and prompts: `@server:uri` mentions, MCP prompts as slash commands
- [ ] `notifications/tools/list_changed` → refresh at the next turn boundary
- [ ] Progress notifications, request timeouts with `notifications/cancelled`

### ACP agent (`ax acp`) — run ax inside Zed, gx, and other ACP clients
- [x] stdio JSON-RPC, protocol version 1, `initialize` with agentInfo and capabilities
- [x] `session/new` (cwd, `mcpServers` from the client merged with ax config)
- [x] `session/prompt` streaming `agent_message_chunk`, `agent_thought_chunk`,
      `tool_call` / `tool_call_update` (kind, status, rawInput, diff content, locations),
      `usage_update`; stop reasons `end_turn`, `max_tokens`, `refusal`, `cancelled`
- [x] `session/request_permission` for writes, edits, commands and MCP tools
      (allow_once / allow_always / reject_once)
- [x] `session/cancel` → abort stream and tool, reply `cancelled`
- [x] Modes (`ask`, `yolo`) and config options (model, effort)
- [ ] Use the client's `fs/read_text_file` / `fs/write_text_file` when offered (unsaved buffers)
- [ ] Use the client's `terminal/*` when offered, embed terminals in tool calls
- [ ] `session/load`, `session/list`, `session/resume` (needs Phase 2 sessions)
- [ ] `plan` updates from a todo tool; `available_commands_update` for slash commands
- [ ] Images in prompts (`promptCapabilities.image`)

### ACP client (`ax -a <agent>`) — drive subscription-backed agents from ax's terminal UI
- [x] Built-in launchers: `claude` (claude-agent-acp), `codex` (codex-acp), `gemini`
      (`gemini --acp`), `fx` (`fx acp`), `opencode` (`opencode acp`); falls back to `npx -y`
      (handshake verified against real fx 0.0.18 and OpenCode 2.3.2)
- [x] User agents from `~/.ax/agents.json` and `~/.gx/agents.json` (same format)
- [x] Render message/thought chunks, tool calls with status, plans, usage
- [x] Permission prompts with the agent's options, showing the command (`rawInput`) and diff (`content`)
- [x] Sign-in offered when `session/new` *or* a prompt reports auth required (Claude Code reports an
      expired login only at prompt time); verified end to end with real Codex 2.12.1
- [x] Auth: terminal auth methods run interactively, `authenticate` for agent methods
- [x] Serve `fs/read_text_file` / `fs/write_text_file`
- [x] Pass ax's MCP servers through `session/new`
- [ ] Serve `terminal/*`
- [ ] Mode / model switching via config options (`/mode`, `/model`)
- [ ] Session list / resume

## Phase 2 — sessions, context, speed proofs  ← next

- [ ] Session persistence: append-only JSONL per session under `~/.ax/sessions/`;
      `ax -c` (continue last in this folder), `ax -r` (pick), `--session <id>`
- [x] Context management: threshold compaction on every request (beta `compact-2026-01-12`,
      `compact_20260112`, default trigger 150K input tokens), `compaction_delta` streaming, blocks replayed
      unchanged; `/compact` on demand (beta `compact-2026-09-04`) replaces the history with the returned
      block; clear "prompt is too long" message; `--no-compact`; `/compact` also an ACP slash command
- [ ] Trim the request body after a compaction block (the API drops everything before it, but ax
      still uploads it); configurable trigger
- [ ] Large tool results stored off-context with a preview + handle (`read_tool_result`)
- [ ] Project instructions: `AGENTS.md` / `CLAUDE.md` (root + nested on demand), `~/.ax/AGENTS.md`
- [ ] Config file `~/.ax/config.json` + project `.ax/config.json` (model, effort, permissions,
      hooks); project config cannot widen permissions
- [ ] Benchmarks in-repo (`bench/`): startup, RSS over a scripted session, first-token
      latency vs. curl baseline, request-body size per turn; CI gate on the budgets above
- [ ] `ax doctor`: auth, connectivity, MCP servers, agents found, sandbox support
- [ ] `--json` / `--stream-json` output for scripts and CI (`ax exec`)
- [ ] Cost display per turn and per session (from the models' price table)

## Phase 3 — tools

- [ ] `grep` (built-in, ripgrep-like: gitignore-aware, parallel, mmap) and `glob`
- [ ] `ls` / tree view respecting .gitignore
- [ ] `multi_edit` (several edits to one file, atomic) and `apply_patch` (unified diff)
- [ ] Edit safety: refuse edits to files changed since last read; show diffs in approvals
- [ ] Background processes: `bash` with `run_in_background`, `bash_output`, `bash_kill`
- [ ] Persistent shell option (cwd/env survive between calls); login-shell env cached
- [ ] `web_fetch` / `web_search` (server tools `web_fetch_20260209`, `web_search_20260209`)
- [ ] `todo` tool (plan list rendered in the UI and sent as ACP `plan`)
- [ ] `ask_user` tool (multiple-choice questions to the user)
- [ ] Image input: paste/drag images and `read_file` on PNG/JPEG returns an image block
- [ ] Notebook-aware edits (.ipynb)
- [ ] LSP bridge (optional): diagnostics after edits, go-to-definition for the model

## Phase 4 — safety

- [ ] Sandboxed `bash`: Seatbelt profiles on macOS (`sandbox-exec`), Landlock + seccomp on
      Linux; modes `read-only`, `workspace-write`, `full-access`; network on/off
- [x] Read-only bash allowlist runs without approval (ls, rg, grep, find without -exec/-delete, git
      status/diff/log/show, ...), quote-aware: anything with `;` `&` `>` `<` `` ` `` `$(` or newlines asks, as
      do unquoted `$` / `{` and programs outside `/bin` and `/usr/bin` when given by path (`./ls`)
- [x] Options are allowlisted per program (`safe_options` in `tools.cpp`): an unknown option asks, so
      `sort -o`, `uniq in out`, `rg --pre`, `fd -x` and the like always do. So do unquoted globs that could
      expand to an option (`rg foo *`; `src/*.cpp` is fine, except for git and uniq, where any unquoted glob
      asks), variables in double quotes, and unquoted non-ASCII text. `ag` and `shasum` always ask. Programs
      are still found on the user's `PATH`, which is trusted. To add an option, show on macOS and Linux that
      it can't write or run anything, and add a test to `test_read_only_options`.
- [x] git runs unprompted only when the repository's config has nothing but known-harmless keys (filters,
      textconv etc. run programs even for `git status`) and there are no submodules; read-only commands also
      run with fsmonitor, hooks, index writes and network off for git
- [x] "Always" remembers a command prefix (`git commit …`, `npm test …`), never all of bash; chained
      commands can't be remembered
- [ ] Persistent permission rules with wildcards: `bash(git status*)`, `edit(src/**)`, `mcp__github__*`;
      allow / ask / deny; user + session scopes
- [ ] Auto mode: a cheap reviewer model (e.g. Haiku) classifies risky actions, with quoted
      evidence checked against the command
- [ ] Secret scrubbing in tool output; `.env`-style files blocked from read by default
- [ ] Undo: snapshot files before edits (`/undo`, `/rewind` to any turn)

## Phase 5 — extensibility

- [ ] Hooks: `pre_tool`, `post_tool`, `user_prompt`, `stop`, `session_start` — shell commands
      with JSON on stdin, can block or rewrite
- [ ] Skills: `SKILL.md` folders from `.ax/skills`, `~/.ax/skills`, `.claude/skills`,
      `.agents/skills`; only name + description in context, body loaded on use
- [ ] Custom slash commands from Markdown files (`.ax/commands/*.md`) with arguments
- [ ] Subagents: `task` tool that runs a child agent with its own context and a tool subset,
      in parallel; named profiles (`.ax/agents/*.md`)
- [ ] MCP server mode (`ax mcp`): expose ax's tools to other agents
- [ ] Library build (`libax`): C API for embedding the agent core

## Phase 6 — terminal UX

- [ ] Line editor (no readline dependency): history, multi-line, Ctrl-R search, paste
      detection, `@file` completion, `/command` completion
- [ ] Markdown rendering in the terminal: code blocks with syntax colors, lists, tables
- [ ] Diff rendering for edits (colored, side-by-side when wide)
- [ ] Status line: model, effort, context %, cost, cwd, git branch
- [ ] Message queueing while a turn runs; Esc to interrupt, double-Esc to rewind
- [ ] Notifications on turn end (terminal bell / OSC 9 / OSC 777)
- [ ] Themes respecting `NO_COLOR`, light/dark detection

## Phase 7 — providers and platforms

- [ ] Model switching mid-session (`/model`), per-message effort
- [ ] Claude on Bedrock / Vertex / Foundry endpoints
- [ ] OpenAI-compatible endpoint (Ollama, OpenRouter, local models) behind a flag
- [ ] Linux static build (musl + mbedTLS or BearSSL) for a single portable binary
- [ ] Release pipeline: universal macOS binary, Linux x86_64/arm64, Homebrew tap, install script
- [ ] Windows (ConPTY, Job Objects) — later

---

## Reference notes

**ACP** (agentclientprotocol.com): JSON-RPC 2.0 over stdio, `protocolVersion: 1`.
Baseline methods: `initialize`, `session/new`, `session/prompt`, `session/cancel`
(notification), `session/update` (notification). Model choice is a config option with
category `model` (`session/set_config_option`); there is no `session/set_model` in the
current schema. `mcpServers` stdio entries use `env: [{name, value}]` arrays.

**MCP** (modelcontextprotocol.io): latest revision 2026-07-28 removes `initialize`,
sessions, ping and server→client requests; every request carries
`_meta["io.modelcontextprotocol/protocolVersion" | "clientInfo" | "clientCapabilities"]`.
Clients probe with `server/discover` and fall back to `initialize` for 2025-11-25 servers.

**Prior art**: fx (Zig, CI gate of 2 ms on `fx help`, deferred "toolbox" tools, off-context
tool results), Codex (Rust, Seatbelt/Landlock sandbox, `exec` mode), opencode (TypeScript/Bun,
plan/build agents), Claude Code (hooks, skills, subagents, permission rules).
