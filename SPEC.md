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
| Binary size, stripped, macOS arm64 | **< 3 MB** (stretch: < 1 MB) | ~1.32 MB |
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
- `--no-feedback` turns the notes off. It doesn't turn off the `write_file` guard (Phase 3), which protects data.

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
      *while* the command ran, since the user may be editing too; ignored files are not covered. Commands that
      run back to back in one response, with no approval or other tool between them, share the snapshot between
      them; the note then says "or just before it". If a file the model read changed in between, ax takes a
      fresh one. The file
      list is read as a stream (up to 100,000 files, 20,000 outside git). When changes can't be tracked, the
      model is told why, once.
- [x] **F2b — Stale-read warnings.** Files the model read that change outside its own tools (the user's
      editor, a watcher) are reported on the next tool result. Covers `read_file`, not files read with bash.
- **F3 — Repeat-failure detection: removed.** It needed identical output, so any timing in it
      (`1 failed in 0.03s`) stopped it working for most test runners.
- [ ] **F4 — Structured build/test output.** Parse `file:line:col: error:` (clang, gcc, rustc, tsc, go) and
      pytest/ctest summaries; show the first N distinct errors (the full log is already saved, see
      Phase 3), and diff against the previous run of the same command ("2 new, 3 fixed").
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
- [ ] **S3 — Circle detection.** Repeated edits to the same region with the same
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

Build order: F1–F2b → F7 → F8, then F4, S1 or F5 depending on the results; each is kept only if the live
benchmark shows it helps.

---

## Phase 0 — core (done)

- [x] Messages API streaming client (SSE), one warm TLS connection per session
- [x] Own JSON codec: ordered keys, strict parsing, UTF-8 sanitizing
- [x] Agent loop: tool use, parallel tool calls answered in one message, retries with backoff. A reply that is
      cut off partway is thrown away and requested again: no tool runs until the whole reply is in
- [x] If the API rejects a request (400 or 413), ax retries without the tool results it hasn't accepted before:
      first the likely one, then all. If that doesn't help, they are put back. A rejected prompt is removed.
      MCP images are checked first, and the API gets their real type
- [x] ax's notes and instruction files come in `<ax-note CODE>` and `<ax-instructions CODE>` tags. CODE is random
      for each session, named in the system prompt, hidden from the user and removed from tool output. Not
      `role: "system"` messages: notes quote file names and output, which shouldn't get that authority, and
      a user message can't come right after one
- [x] Thinking blocks replayed unchanged (signatures kept); append-only history
- [x] Adaptive thinking + effort, eager input streaming, automatic prompt caching
- [x] Server-side refusal fallbacks; a refused turn is removed, and the next prompt lists the tool calls in it
      that may have changed something
- [x] Tools: `read_file`, `write_file`, `edit_file`, `bash`, `process` (see Phase 3)
- [x] Approvals (yes / always / no / feedback), `--yolo`
- [x] Approvals show the whole command, diff or MCP input, in the terminal, to ACP clients and for `ax -a`
      agents. Terminal output makes control characters and invisible or direction-changing Unicode visible,
      so text can't disguise itself.
- [x] Approval safety: typed-ahead and pasted input is flushed before every prompt, Enter alone never
      approves, and without a TTY approvals are denied unless `-y` (fix for a piped blank line running `rm`)
- [x] Child processes get only fds 0–2: `posix_spawn` + `POSIX_SPAWN_CLOEXEC_DEFAULT` on macOS, close-all
      after fork on Linux; empty signal mask; used for bash, MCP servers, ACP agents and login flows
- [x] Commands return as soon as they exit: `run_process` and `Processes` wait on the output and the exit together (kqueue on
      macOS, pidfd on Linux, short backoff polling where neither works) instead of sleeping between checks
- [x] Multi-line paste stays one prompt
- [x] Ctrl-C interrupts streams and commands
- [x] One-shot mode (`ax "prompt"`) and interactive REPL. One-shot exits 0 only when the turn finished (`end_turn`), 130 if
      interrupted, otherwise 1; `--max-turns` limits model requests per prompt
- [x] Unit tests and CLI end-to-end tests against a mock API (`cli_test.py`), both in CTest; ASan/UBSan build.
      The other scripts in `tests/e2e` are run by hand.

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
- [x] HTTP requests have time limits too (30 s to connect, 10 min for a call). Ctrl-C works while servers connect,
      and ax says which ones failed and carries on without them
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
- [ ] `session/load`, `session/list`, `session/resume` (sessions are saved only in the terminal so far)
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

- [x] Session persistence: append-only JSONL per session in `~/.ax/sessions/` (folder 0700, files 0600); `ax -c`
      (continue last in this folder), `ax -r` (pick), `--session <id>`, `--no-save`. The format is in `session.hpp`
      - Every change to the history (prompts, replies, compaction, undone turns, replaced results) is a `splice` record,
        made by `Agent::change()`, so loading can't bring back what was removed. Tool results are the one exception:
        they are saved one by one, and a `results` record makes them a message.
      - The system prompt (with its date and tag code), tools and cache id are saved and sent again unchanged, because
        thinking and the prompt cache depend on them. So built-in tools must keep accepting the inputs that saved
        definitions describe. MCP tools that are gone, changed or new can't be called, and the user is told.
      - A call is recorded before it runs, and synced to disk first if it may change something. After a crash, calls
        with a result keep it, started ones have an unknown outcome, and the others didn't run. None is run again.
      - A half-written last record is cut off. Any other damage, or another version, is an error. Tests cut a
        conversation off after every record and partway through each one.
      - If saving fails, the file is renamed to `.incomplete`, which works on a full disk, and ax carries on without
        saving. Resuming tells the model that part is missing, and then any call without a result is unknown.
      - `flock` keeps a session open in one ax at a time. Sessions stay with their folder and provider: the prompt
        names the folder, and histories differ between APIs.
      - After resuming, approvals, processes and the files that count as read start afresh, but process numbers aren't
        reused. A note gives the date and says all this, and instructions are sent again.
- [x] Chat history: `ax sessions`, `/history` and `/show`. Records mark where turns start and which are undone, so a
      chat can be rebuilt in full after compaction. Tool output is shown as a short preview, and ax's notes and tag
      codes are left out. Reading one takes no lock, so it works while another ax has it open
- [x] Switching: `/resume`. The other conversation is opened first, so a failure changes nothing. Then a new `Agent`
      takes over: processes stop, and approvals and unsent attachments are dropped
- [x] Forking: `--fork [--at n]` and `/fork [n]`. The records up to the end of that turn are copied byte for byte, so
      the prompt, tools and thinking stay valid, and a fork from before a compaction has the full history. The folder,
      provider and sign-in are checked first, and the copy is checked before it gets its name, so a failure leaves
      nothing behind. A turn in progress in another ax can't be copied, but earlier ones can
- [x] Attaching past chats: `--attach` and `/attach`, with optional turns. They go in an `<ax-note>` (so this works
      in sessions with older system prompts) that says they are background, not instructions. Tool output is left
      out: it can be long, out of date, or written by someone else. So are notes, so attached chats don't nest. They
      go with one prompt and aren't sent again if it is rejected or refused, since they may be why
- [ ] Search across saved chats, and a tool for the model to look something up in one (with approval)
- [ ] Undo file changes when forking (needs F5 checkpoints)
- [ ] Delete old sessions: a command, and a limit on age or size
- [x] Context management: on-demand compaction only (beta `compact-2026-09-04`), since threshold compaction can't
      run once the history has an on-demand summary. At about 150K tokens, or if a request turns out to be too
      long, ax summarizes everything before the model's latest reply. That is exactly what an earlier request
      sent, so it fits, and thinking in the kept messages stays valid. If it fails, ax carries on and tries
      again 50K tokens later. `/compact` (also in ACP) summarizes everything. `--no-compact` turns off automatic
      compaction. Token totals include summaries (`usage.iterations`) and replies that were cut off
- [ ] Configurable compaction trigger
- [x] Large command output is saved to a file, with a preview and its path in the result (see Phase 3).
      Not done for MCP results
- [x] Project instructions: `~/.ax/AGENTS.md`, then `AGENTS.md` (or `CLAUDE.md` in a folder without one) from
      the repository root down to cwd, sent before the first prompt and again after compaction, which drops
      them. Deeper ones go with the first `read_file` / `write_file` / `edit_file` result from their folder
      (not with bash). They are only added to new messages, so the cached history never changes. Limits: 32 KB
      per file, about 64 KB per message. Because they are sent without asking, project files that lead outside
      the project, to secrets or to something other than a regular file are skipped with a warning, and a
      parent `.git` owned by another user isn't trusted. `--no-instructions` turns this off.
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
- [x] Write safety: `write_file` refuses to replace a non-empty file unless all of it has been read, in one or
      more parts, and it hasn't changed since. This is checked before approval and again before writing. Edits
      don't count as reading, and an edit after a partial read starts it over. So does compaction, or removing
      a turn. `edit_file` isn't blocked: its text must match the current file exactly.
- [x] Safe writes (`write_all`): a temporary file next to the old one is written, synced and renamed over it,
      keeping its owner, permissions, ACL, extended attributes and symlinks. Hard links, and files that can't be
      replaced like that, are overwritten in place, and the old content is put back if that fails
- [x] `edit_file` treats `\n` and `\r\n` as equal when matching and keeps the line endings at each match
      (`write_file` writes exactly what it is given)
- [x] Long-running and interactive commands, with one extra tool. `bash(command, wait_ms, tty)` returns when the
      command ends or its wait does; then it keeps running as a numbered process. `process(id, input, wait_ms,
      stop)` returns its new output and status, types into it, or stops it.
      - A thread per command reads its output, so a background job can still write after its shell exits.
      - Each command gets its own session without ax's terminal, so it can't prompt there. Stopping it finds the
        jobs in other process groups: SIGTERM, up to 2 s, then SIGKILL. It isn't reaped until its output closes,
        so its pid can't have been reused. Programs that start their own session (daemons) are left alone, and so
        are redirected jobs (`cmd > log &`) whose command has ended.
      - `tty` runs it in a real terminal (`TERM=dumb`, 120x40). Output becomes plain text; there is no terminal
        emulator, so no full-screen programs. ax refuses lines that the terminal would silently cut short.
      - Output past 30,000 characters, and all output of processes, is saved in a private temporary folder: the
        first 16 MB, then the most recent 1 MB. Logs are kept for running processes and the last 20 that ended,
        and deleted on exit. Reading them doesn't ask, unless a link leads out of the folder.
      - Starting a terminal and every input need approval and can't be remembered. The approval shows the process,
        the last line it printed, control keys, and whether Enter is pressed. Checking and stopping don't ask.
      - The model hears about a process that ended on the next tool result or prompt, with the end of its output
        if it failed. After compaction or a refused turn it gets the list again.
      - At most 16 run at once. They stop when ax exits, on `/clear`, and on SIGTERM, SIGHUP (and SIGINT for
        `ax acp`). Ctrl-C stops the command being run, but only the wait for a process. If ax is killed with
        SIGKILL they are left running. `/ps` and `/stop <id>` are for the user.
- [x] Persistent shell: a `tty` process running `bash` keeps its folder and variables
- [x] `ax acp` loads the login shell's environment at startup, since apps started from the Dock or a desktop
      have a bare PATH. The shell runs once from the home folder (so no project hooks run) in its own session,
      for at most 5 s, or 2 s more for login files only. The editor's variables win; its own PATH entries
      come first, then the shell's. Providers' keys and addresses are all taken or all left, so a key from the editor
      can't be sent to an address from a startup file. If the shell doesn't answer, ax warns and continues.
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
- [x] "Always" remembers the exact command, except for `git add …` and `git commit …`. Other programs'
      arguments can run code (`bash -c`, `npm test --script-shell`, `go test -exec`). Chained commands can't
      be remembered.
- [x] For `write_file` and `edit_file`, "always" covers that tool on ordinary files in the workspace, checked again
      for each call (`ordinary_write`). Links are followed the way the write does (`follow_links`), so a link to a
      missing file can't create one outside. Anything outside, hidden (`.git`, `.mcp.json`, `.vscode` …), secret,
      hard-linked or not a regular file asks, existing or not, with no "always". So does every write if the workspace
      contains the home folder, or is in a `.git`, `.ax` or `.gx` folder. This isn't a sandbox: another process
      could still change a path between the check and the write.
- [x] Reading outside the workspace (after following symlinks) or reading a file that usually holds secrets
      (`.env`, keys, `.ssh/` …) asks, for `read_file` and for auto-approved commands that name one; so do
      `jq` and `ps` forms that can print environment variables. This isn't a sandbox: `grep -r` or `git diff`
      can still show a secret file they weren't given by name.
- [x] Child processes don't get providers' API keys. `spawn_child` removes them unless `keep_keys` is set, so a new
      launcher is safe by default. Only `ax -a` agents and their sign-in set it. The login shell gets them as explicit
      `env`, since startup files may check them. The user can name keys to pass on in `AX_PASS_KEYS`, and an MCP
      server's `env` still works. Addresses (`*_BASE_URL`) and other variables are passed on. This isn't a sandbox:
      commands run as the same user, so they can read files and ax's starting environment (`ps eww` does on macOS; `/proc` is untested).
- [ ] Persistent permission rules with wildcards: `bash(git status*)`, `edit(src/**)`, `mcp__github__*`;
      allow / ask / deny; user + session scopes
- [ ] Auto mode: a cheap reviewer model (e.g. Haiku) classifies risky actions, with quoted
      evidence checked against the command
- [ ] Secret scrubbing in tool output; enforce secret-file rules for all commands (needs the sandbox)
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
- [x] Responses API (`responses.cpp`): OpenAI, xAI, Vercel AI Gateway, OpenCode, or any server that has it
      (`OPENAI_BASE_URL`). Requests are stateless (`store: false`). Output items, with their encrypted reasoning, are
      sent back unchanged. After a model change, earlier reasoning is left out, as the new model may not be able to
      read it. Images from tools follow in a user message, since not every provider takes them in results. Schemas
      are sent with `strict: false`, so optional fields stay optional
- [x] Compaction on these providers: the model writes the summary as an ordinary reply that isn't shown, and it goes
      first in the history as an `<ax-note>`. Otherwise it works as it does for Claude
- [x] Choosing a provider (`provider.cpp`): `-p`, `AX_PROVIDER`, Anthropic if it has a key, or the only one set up.
      ax never guesses between several. `ax models` lists a provider's models
- [x] Sign in with ChatGPT (`chatgpt.cpp`), as documented at developers.openai.com/siwc/token-sharing-open-source:
      a public client registered at the first sign-in, PKCE, a callback on 127.0.0.1 checked against `state`, and
      the ID token's signature (RS256, against OpenAI's keys), issuer, audience, nonce and expiry. The session is
      saved atomically, mode 0600. Refresh tokens work once, so refreshing holds a file lock. Nothing is kept unless
      the user allowed plan use. `AX_TEST_CHATGPT` replaces OpenAI's server in tests, and only with 127.0.0.1
- [x] `provider_test.py` covers this against mock servers, with real RSA signatures (it needs `openssl`)
- [ ] Try `ax login` and each provider's API for real. So far only the model lists and starting `ax -a grok` and
      `ax -a opencode` have been
- [ ] Chat Completions API, for servers that have nothing else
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
