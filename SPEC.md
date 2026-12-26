# serane — spec and roadmap

Design record and roadmap. For what ships today, the [README](README.md) and [docs](docs/) are
current; figures below are the budgets and measurements of their time.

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
| Cold start (`serane --version`) | < 5 ms | ~2.4 ms |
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

## What makes serane different: the harness tells the model what happened

Other harnesses act and then make the model look around to find out what happened: re-read files, re-run
builds, scroll through logs, retry. serane watches the workspace natively and puts the answer in the tool result,
so the model spends fewer turns and tokens. This, not feature count, is serane's pitch.

Rules for everything in this section:
- **Append only.** Notes are added to the tool result being returned; history is never rewritten, so the
  prompt cache keeps hitting.
- **Short and factual.** Every note is capped in size and quotes real paths, lines and output.
- **Never on the critical path by surprise.** Deterministic code first; anything slow is bounded by a timeout.
- **Nothing the workspace supplies may run.** Automatic checks only *parse* code. Compiler flags from project
  files go through an exact allowlist (no `@file` values), file paths can't be read as options, and serane's own
  git calls switch off fsmonitor, hooks, index writes and network. Checkers come from the user's `PATH`.
  Each known way around this has a regression test (`test_feedback_safety`).
- **Claim only what was checked.** Notes say what serane compared; when it can't compare, it makes no claim.
- `--no-feedback` turns the notes off. It doesn't turn off the `write_file` guard (Phase 3), which protects data.

### Feedback layer (deterministic, no model)
- [x] **F1 — Edits report syntax errors.** After `write_file` / `edit_file`, a parse-only check of that file
      runs and its errors are appended: C/C++ via `-fsyntax-only` with include/define flags from
      `compile_commands.json`, Python (`ast.parse`), JSON (built-in parser), shell (`bash -n`), JS
      (`node --check`), Go (`gofmt -e`), Ruby (`ruby -c`), PHP (`php -l`). A file is checked after its last write in a
      response, so an error a later call fixes is never shown; inside `exec` each call is checked as it runs.
      Commands and mutating MCP calls also queue checks. Four checks / 10 s checker budget per batch, a bounded
      128-file queue, and explicit notes when checks remain. Missing toolchains, unsupported types, cancellation
      and timeouts are distinct outcomes; repeated skip reasons are suppressed. Compile databases are cached
      until their file identity changes. Sensitive and outside-workspace files are skipped. Files without a database entry (headers, new files) borrow
      a neighbour's flags, and the note says the result may be wrong.
- [x] **F2 — Change report after commands.** Every non-read-only `bash` call is bracketed by a workspace
      snapshot (`git ls-files -co --exclude-standard`, or a bounded walk outside git; mtime, ctime, size, mode, inode, device). The
      result lists new / modified / deleted files, flagging files the model had read. It says they changed
      *while* the command ran, since the user may be editing too; ignored files are not covered. Commands that
      run back to back in one response, with no approval or other tool between them, share the snapshot between
      them; the note then says "or just before it". If a file the model read changed in between, serane takes a
      fresh one. The file
      list is read as a stream (up to 100,000 files, 20,000 outside git). When changes can't be tracked, the
      model is told why, once. Mutating MCP calls use the same observer. Process polls, including zero-wait
      polls, and completion notices compare against the last observation so delayed writes are covered.
- [x] **F2w — File watcher.** On macOS, in a plain git repository on a local volume, an FSEvents stream reports
      which paths were touched, and snapshots are brought up to date by checking only those: one `lstat` per
      touched file, and a `git ls-files` limited to new files and folders (a burst in an ignored folder such as
      `build/` is one question). Before each update a cookie file in `.git/` confirms that every earlier event has
      arrived. A full listing is taken instead when the watcher can't vouch for the result: dropped events, an
      unconfirmed cookie, a changed `.gitignore`, index or `info/exclude`, or too many paths. The watcher starts with
      the first snapshot, its dispatch queue is idle while nothing changes, and `--no-watch` turns it off. Usage
      records count full and incremental snapshots and fallbacks. `SERANE_WATCH_VERIFY=1` (tests) checks every update
      against a full listing and aborts on a mismatch. Not yet: Linux (inotify) and worktrees (`.git` file) take
      full listings, and the 100,000-file cap still applies.
- [x] **F2b — Stale-read warnings.** Files the model read that change outside its own tools (the user's
      editor, a watcher) are reported on the next tool result. Covers `read_file`, not files read with bash.
- **F3 — Repeat-failure detection: removed.** It needed identical output, so any timing in it
      (`1 failed in 0.03s`) stopped it working for most test runners.
- [x] **F4 — Structured build/test output, initial adapters.** Parse clang/gcc-style located errors, CMake
      errors and CTest summaries; deliver a tagged verification note independently of optional log previews.
      Show bounded distinct findings and compare identical commands ("2 new, 3 not reported this run").
      Further language/test-runner adapters remain future work.
- [x] **Feedback state.** A bounded 32-entry ledger survives compaction, folding and saved-session resume.
      Summaries are capped at 4 KB; tool feedback shares 6 KB per batch, reserving space for final checks.
      File checks retain the checked version; workspace checks retain a snapshot revision. Results become
      stale when their observed inputs change; resumed evidence is always stale. Inconclusive checks retain
      previous unresolved failures. Read bytes carry SHA-256 fingerprints, checked again just before replacement.
- [x] **Event bus.** What serane observes is published as typed events (`events.hpp`): file written, changed or
      deleted, read gone stale, tracking problem, process ended, verification, check result. Each event has a
      sequence number and, while a tool call runs, that call as its cause. Observers (`ReadLedger`,
      `ChangeObserver`) publish; `Feedback` subscribes and turns events into evidence and notes. The bus is
      synchronous and single-threaded, and a handler cycle stops at depth 8. Notes are typed (`notes.hpp`):
      when a batch fits its budget they come out in the order added; over budget, the most important are kept
      (syntax errors, then build/test findings, process ends, stale reads, tracking problems, file changes,
      passing checks, skips). The agent hands notes to the model at one place (`Agent::deliver`): after tool
      results, at the start of a turn and after compaction. The file watcher (F2w) is a source; wakes are a
      delivery point that starts a turn.
- [x] **Wakes.** In the interactive terminal (not one-shot runs or ACP), the model can ask with the `wake` tool
      to be woken when a background process ends or prints a text, when files matching a glob change (macOS
      with the watcher only; batched after 2 s of quiet), after N seconds, or every N seconds (at least 60).
      At most 16 rules; all but `every_s` fire once; they end with the session. `WakeHub` (`wakes.hpp`) is
      fed from process reader threads and the FSEvents queue, and a self-pipe wakes the idle prompt, which
      polls stdin and that pipe with the next deadline as its timeout, so nothing runs while nothing is due.
      What fires starts a turn tagged "Woken by your wake rules, not by a message from the user", which asks
      for approvals like any other. Only events while serane is idle count: its own file writes don't wake it, an
      exit the model already saw in a turn drops its rule, and what fires during a turn is delivered right
      after it (or, if the user spoke, with their message). At most 5 woken turns in a row without a message
      from the user (`--max-wakes`); then rules pause until the user speaks. `/wakes` lists, `/wakes off` and
      `/clear` cancel; `--no-wake` removes the tool. Linux file wakes wait for an inotify watcher.
- [ ] **F5 — Instant checkpoints.** (For undo, see Phase 4. This is about the model trying things out.) `clonefile()` (APFS) / reflinks (btrfs, XFS) / copy fallback:
      `checkpoint` + `rollback` tools for the model, `/rewind` for the user; later, try two approaches in two
      clones and keep the one whose tests pass.
- [ ] **F6 — Outline reads.** `read_file(outline=true)` returns signatures with line numbers (per-language
      regexes, no tree-sitter), so orienting in a repo costs a fraction of full reads.
- [ ] **F7 — Record and replay.** `serane --record` saves every request/response as JSONL; `serane replay` runs a
      recorded session against the mock API. Catches harness regressions. Recorded replies don't react to
      different notes, so replay can't measure turns or tokens saved.
- [ ] **F8 — Live benchmark.** 10–20 small tasks with a live model, with and without `--no-feedback`, several
      runs each, within an agreed budget: success rate, turns, tokens, cost, time. The paired runner and smoke
      fixtures are in `benchmarks/`; dry-run is the default, and live requests require `--execute`.
      Usage logs include the feedback switch, cumulative feedback/check timing, count, skip and timeout metrics, and
      reasoning tokens, so written output and thinking can be told apart.

### Sidecar (optional, model-assisted)
A small fast model (default `claude-haiku-5-5`; later any OpenAI-compatible local model) that the main
agent never commands. It improves tool results on its own. Off by default (`--sidecar`).

Principle: **the model decides once, code does it every time after.** The sidecar produces artifacts that
the deterministic layer then uses; it is not in the loop on every edit.

- [ ] **S1 — Project setup.** On first run in a repo (and when build files change) it reads build and CI
      files and writes `.serane/checks.json`: per-file check, build, test, and error-line format. F1 and F4 use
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
  evidence (file:line, log lines). serane checks the quotes exist and drops notes whose quotes don't match.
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
- [x] If the API rejects a request (400 or 413), serane retries without the tool results it hasn't accepted before:
      first the likely one, then all. If that doesn't help, they are put back. A rejected prompt is removed.
      MCP images are checked first, and the API gets their real type
- [x] serane's notes and instruction files come in `<serane-note CODE>` and `<serane-instructions CODE>` tags. CODE is random
      for each session, named in the system prompt, hidden from the user and removed from tool output. Not
      `role: "system"` messages: notes quote file names and output, which shouldn't get that authority, and
      a user message can't come right after one
- [x] Thinking blocks replayed unchanged (signatures kept); append-only history
- [x] Adaptive thinking + effort, eager input streaming, automatic prompt caching
- [x] Server-side refusal fallbacks; a refused turn is removed, and the next prompt lists the tool calls in it
      that may have changed something
- [x] Tools include `search`, `read_file`, `write_file`, `edit_file`, `apply_patch`, `bash`, `process`, `exec` (see Phase 3)
- [x] Approvals: an arrow-key list (yes / always / no / tell serane what to do instead); modes `auto` (default), `ask`, `read` and `sudo` via `--approvals`, `$SERANE_APPROVALS` or `/approvals`
- [x] Auto mode leans on undo: shell commands that only change ordinary files in the folder (`rm`, `mv`, `cp`, `chmod`,
      `sed -i` with edit-only scripts, `tee`, redirections, local git commands) run without asking
      (`change_commands.cpp`). Paths are checked from every folder an earlier `cd` may have left the shell in.
      A fixed list of dangerous commands (`danger.cpp`) is never remembered by "always" and says why it asks; it
      only explains, since an allowlist, not a denylist, decides what runs. `test_approvals` holds a must-run list
      and a must-ask list; a must-ask command that runs fails the build
- [ ] Approval rules: "always" offers an editable pattern (`npm install *`), for the session or saved in
      `~/.serane/approvals.json`; deny rules too; a project's own files can't add rules
- [x] Approvals show the whole command, diff or MCP input, in the terminal, to ACP clients and for `serane -a`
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
- [x] One-shot mode (`serane "prompt"`) and interactive REPL. One-shot exits 0 only when the turn finished (`end_turn`), 130 if
      interrupted, otherwise 1; `--max-turns` limits model requests per prompt
- [x] Unit tests and CLI end-to-end tests against a mock API (`cli_test.py`), both in CTest; ASan/UBSan build.
      The other scripts in `tests/e2e` are run by hand.

## Phase 1 — protocols: MCP + ACP  (core done; remaining items below)

### MCP client
- [x] Config: `.mcp.json` (project), `~/.serane/mcp.json` (user); `{"mcpServers": {...}}`, VS Code
      `{"servers": {...}}` also accepted; `${VAR}` expansion in env/headers
- [x] stdio transport: newline-delimited JSON-RPC, stderr captured, SIGTERM→SIGKILL shutdown
- [x] Dual-era lifecycle: probe `server/discover` (2026-07-28, `_meta` on every request),
      fall back to `initialize` / `notifications/initialized` (2025-11-25 and older)
- [x] Streamable HTTP: POST with `Accept: application/json, text/event-stream`, JSON or SSE
      replies, `MCP-Protocol-Version`, `Mcp-Method`/`Mcp-Name` headers, legacy `Mcp-Session-Id`
- [x] `tools/list` with pagination → tools named `mcp__<server>__<tool>`; `tools/call`
      with text/image/resource content, `structuredContent`, `isError`
- [x] HTTP requests have time limits too (30 s to connect, 10 min for a call). Ctrl-C works while servers connect,
      and serane says which ones failed and carries on without them
- [x] Servers connect in parallel in the background
- [x] Approval required unless the tool is annotated `readOnlyHint`
- [x] The gx app has one tool, `gx_use_tool`, for everything from screenshots to `terminal_run`. `gx_tool` gets the real
      one, and an unclear or repeated `name` counts as none. Only a fixed list on the `gx-browser` server runs without
      asking (`gx_tool_only_reads`). On any server, "always" depends on the real tool (`always_key`), so it can't go
      from the browser to running commands. Tools it doesn't know are remembered only as exact calls.
- [ ] `/mcp` command: list servers, status, tools, stderr tail; reconnect
- [x] Tools on demand (`mcp_catalog.cpp`): MCP tools aren't in `tools`. One tool that never changes, `mcp`, has the actions
      search, describe and call.
      - `unwrap_mcp` turns a call into the real tool and its input before anything else sees it: approval, "always", undo,
        crash records, what the user and editors see, and `/show`. It only accepts names that start with `mcp__`.
      - A list of servers goes before the first prompt, in `<serane-tools CODE>` tags, because servers write the text: it
        is data, unlike `<serane-note>`. It fits a budget: first the names of all the tools, then what they do, then
        full definitions, smaller servers first. It is sent again if a server connects or fails, after compaction and on resuming.
      - A call only runs if the model has seen the tool's current definition in the context it has now. Definitions in results
        that it hasn't replied to don't count, so describing and calling in one reply isn't enough. Otherwise it gets
        the definition. Missing required inputs, and ones that aren't allowed, are refused before asking the user.
      - The first request waits at most 1 s for servers. Searching all servers waits up to 15 s; one server, or a call to its
        tool, waits until it connects or fails. Ctrl-C and sending a message now end any wait.
      - Server ids are decided before any connect and never have `__` in them, so a name can't mean the tools of two
        servers, whichever connects first. Long or repeated tool names end in a hash.
      - Conversations saved with MCP tools in `tools` keep using those, with the rules under Phase 2. So do ones that
        started without any MCP server, so they can't use any.
      - `mcp_test.py` checks this.
- [ ] OAuth 2.1 for HTTP servers: protected-resource metadata, PKCE (S256), RFC 8707
      `resource`, client ID metadata documents → pre-registered → DCR, token storage
- [ ] `InputRequiredResult` (modern) / server requests (legacy): elicitation (form) and roots
- [ ] Resources and prompts: `@server:uri` mentions, MCP prompts as slash commands
- [ ] `notifications/tools/list_changed` → refresh at the next turn boundary
- [ ] Progress notifications, request timeouts with `notifications/cancelled`

### ACP agent (`serane acp`) — run serane inside Zed, the gx app, and other ACP clients
- [x] stdio JSON-RPC, protocol version 1, `initialize` with agentInfo and capabilities
- [x] `session/new` (cwd, `mcpServers` from the client merged with serane config)
- [x] `session/prompt` streaming `agent_message_chunk`, `agent_thought_chunk`,
      `tool_call` / `tool_call_update` (kind, status, rawInput, diff content, locations),
      `usage_update`; stop reasons `end_turn`, `max_tokens`, `refusal`, `cancelled`
- [x] `session/request_permission` for writes, edits, commands and MCP tools
      (allow_once / allow_always / reject_once)
- [x] `session/cancel` → abort stream and tool, reply `cancelled`
- [x] Modes (`auto`, `ask`, `read`, `sudo`) and config options (model, effort)
- [ ] Use the client's `fs/read_text_file` / `fs/write_text_file` when offered (unsaved buffers)
- [ ] Use the client's `terminal/*` when offered, embed terminals in tool calls
- [ ] `session/load`, `session/list`, `session/resume` (sessions are saved only in the terminal so far)
- [ ] `plan` updates from a todo tool; `available_commands_update` for slash commands
- [ ] Images in prompts (`promptCapabilities.image`)

### ACP client (`serane -a <agent>`) — drive subscription-backed agents from serane's terminal UI
- [x] Built-in launchers: `claude` (claude-agent-acp), `codex` (codex-acp), `gemini`
      (`gemini --acp`), `fx` (`fx acp`), `opencode` (`opencode acp`); falls back to `npx -y`
      (handshake verified against real fx 0.0.18 and OpenCode 2.3.2)
- [x] User agents from `~/.serane/agents.json` and `~/.gx/agents.json` (same format)
- [x] Render message/thought chunks, tool calls with status, plans, usage
- [x] Permission prompts with the agent's options, showing the command (`rawInput`) and diff (`content`)
- [x] Sign-in offered when `session/new` *or* a prompt reports auth required (Claude Code reports an
      expired login only at prompt time); verified end to end with real Codex 2.12.1
- [x] Auth: terminal auth methods run interactively, `authenticate` for agent methods
- [x] Serve `fs/read_text_file` / `fs/write_text_file`
- [x] Pass serane's MCP servers through `session/new`
- [ ] Serve `terminal/*`
- [ ] Mode / model switching via config options (`/mode`, `/model`)
- [ ] Session list / resume

## Phase 2 — sessions, context, speed proofs  ← next

- [x] Session persistence: append-only JSONL per session in `~/.serane/sessions/` (folder 0700, files 0600); `serane -c`
      (continue last in this folder), `serane -r` (pick), `--session <id>`, `--no-save`. The format is in `session.hpp`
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
      - If saving fails, the file is renamed to `.incomplete`, which works on a full disk, and serane carries on without
        saving. Resuming tells the model that part is missing, and then any call without a result is unknown.
      - `flock` keeps a session open in one serane at a time. Sessions stay with their folder and provider: the prompt
        names the folder, and histories differ between APIs.
      - After resuming, approvals, processes and the files that count as read start afresh, but process numbers aren't
        reused. A note gives the date and says all this, and instructions are sent again.
- [x] Chat history: `serane sessions`, `/history` and `/show`. Records mark where turns start and which are undone, so a
      chat can be rebuilt in full after compaction. Tool output is shown as a short preview, and serane's notes and tag
      codes are left out. Reading one takes no lock, so it works while another serane has it open
- [x] Switching: `/resume`. The other conversation is opened first, so a failure changes nothing. Then a new `Agent`
      takes over: processes stop, and approvals and unsent attachments are dropped
- [x] Forking: `--fork [--at n]` and `/fork [n]`. The records up to the end of that turn are copied byte for byte, so
      the prompt, tools and thinking stay valid, and a fork from before a compaction has the full history. The folder,
      provider and sign-in are checked first, and the copy is checked before it gets its name, so a failure leaves
      nothing behind. A turn in progress in another serane can't be copied, but earlier ones can
- [x] Attaching past chats: `--attach` and `/attach`, with optional turns. They go in an `<serane-note>` (so this works
      in sessions with older system prompts) that says they are background, not instructions. Tool output is left
      out: it can be long, out of date, or written by someone else. So are notes, so attached chats don't nest. They
      go with one prompt and aren't sent again if it is rejected or refused, since they may be why
- [x] Handing off: `/handoff [provider[:model]] [message]`. Histories differ between APIs and reasoning can't be read by another
      model, so this starts a new conversation with a bounded account in an `<serane-note>`, made from the log (no model is
      asked, since the old one may be at its limit). Each line of command output is marked, so it can't pass for a message.
      The first line of the new file has `handoff_from` and `handoff_turns`, so a second handoff includes the turns from the
      whole chain, up to where each was handed over. The provider is checked before anything changes. If the API rejects the
      first prompt, the account goes with the next one, unless it was too long. Only in interactive sessions so far
- [ ] Search across saved chats, and a tool for the model to look something up in one (with approval)
- [ ] Undo file changes when forking (needs F5 checkpoints)
- [ ] Delete old sessions: a command, and a limit on age or size
- [x] Context management: on-demand compaction only (beta `compact-2026-09-04`), since threshold compaction can't
      run once the history has an on-demand summary. At 50% of the model's context window (150K tokens if it isn't known;
      `--compact-at`/`SERANE_COMPACT_AT` sets another share or a number of tokens; the window is from `SERANE_CONTEXT_WINDOW`,
      models.json or the catalog, or learned from a "too long" error that states it, until the model changes),
      or if a request turns out to be too
      long, serane summarizes everything before the model's latest reply. That is exactly what an earlier request
      sent, so it fits, and thinking in the kept messages stays valid. If it fails, serane carries on and tries
      again 50K tokens later. `/compact` (also in ACP) summarizes everything. `--no-compact` turns off automatic
      compaction. Token totals include summaries (`usage.iterations`) and replies that were cut off
- [x] Compaction trigger follows the context window (`SERANE_CONTEXT_WINDOW`, or learned from errors)
- [x] Prompt caching per provider and model from a catalog (`catalog.cpp`): how it's asked for, `SERANE_CACHE_RETENTION`
      (short, long, none; a refused long lifetime is dropped for that model), prices and lifetimes for warming, effort
      changes in the conversation, and context windows
- [x] Effort changes as conversation messages where the model takes them (Anthropic's per-message effort, OpenAI's
      `configuration_update`), so the request's effort and the cache stay: the history's first effort is saved with
      its splice records (`base_effort`), and a prompt sent at another effort carries `effort`, sent before it
- [x] Idle cache warming for Claude (`SERANE_CACHE_WARMING`): after a turn, the last request again with `max_tokens: 0`
      and no streaming at 90% of the entry's lifetime, for 30 minutes, while 15% of a miss's extra cost is at least
      $0.05 more than the refresh. Stops before anything else uses the history or the API
- [x] Folding older tool results (`SERANE_FOLD_RESULTS`, `src/fold.cpp`, after caveman's aged-output compaction): the
      last 4 results and those under 1,000 bytes stay. Others keep their first 2 and last 3 lines and up to 16
      error, warning or test-total lines, with the original in an uncounted `Processes::keep` file. Dense results can
      fold to just the log path. A `read_file` result becomes a path and available line range and the file can be
      read again in full. At 80% of the automatic compaction threshold, savings of 2,500 tokens suffice. serane notes are
      dropped, instructions kept whole. Done with splice records, before compaction is checked, when the cache is
      cold (expired, `none`, or already broken) and it saves 2,500+ tokens, or when warm with 12+ candidates,
      10,000+ tokens and 18 requests since the last fold, if read × saved × clamp(0.35 × requests, 8, 20) >
      1.6 × (write − read) × the tokens from the first folded message on
- [x] A repeated `read_file` of unchanged lines sends only serane's "Not shown again" note, not the lines as well
      (`Feedback::repeated`). A read such a note points back at isn't folded, and after compaction a kept note
      says the lines were summarized and to read them again
- [x] Large command output is saved to a file, with a preview and its path in the result (see Phase 3).
      Long MCP results are saved too (`Processes::keep`). The limit is for all of a result's text blocks together, and
      they are saved as one file, so a result can't push out its own files
- [x] Project instructions: `~/.serane/AGENTS.md`, then `AGENTS.md` (or `CLAUDE.md` in a folder without one) from
      the repository root down to cwd, sent before the first prompt and again after compaction, which drops
      them. Deeper ones go with the first `read_file` / `write_file` / `edit_file` result from their folder
      (not with bash). They are only added to new messages, so the cached history never changes. Limits: 32 KB
      per file, about 64 KB per message. Because they are sent without asking, project files that lead outside
      the project, to secrets or to something other than a regular file are skipped with a warning, and a
      parent `.git` owned by another user isn't trusted. `--no-instructions` turns this off.
- [ ] Config file `~/.serane/config.json` + project `.serane/config.json` (model, effort, permissions,
      hooks); project config cannot widen permissions
- [ ] Benchmarks in-repo (`bench/`): startup, RSS over a scripted session, first-token
      latency vs. curl baseline, request-body size per turn; CI gate on the budgets above
- [ ] `serane doctor`: auth, connectivity, MCP servers, agents found, sandbox support
- [ ] `--json` / `--stream-json` output for scripts and CI (`serane exec`)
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
- [x] `search` groups hits by path with optional lexical function signatures. Literal, file and declaration
      modes are built in. Regex mode uses ripgrep over the same eligible files and is offered only when `rg` is
      on PATH. A file that changes after ripgrep read it is skipped and listed in `changed_during_search`.
- [x] `edit_file` treats `\n` and `\r\n` as equal when matching and keeps the line endings at each match.
      Ambiguous edits report a count and up to 12 line numbers. Misses may include a candidate diff.
      Neither case writes to disk. `write_file` writes exactly what it is given.
- [x] Write results confirm themselves: line counts for `write_file` and each `apply_patch` file, the line of an
      `edit_file` replacement, and "Syntax check passed" when a checker ran clean, so the model needn't re-check
      with `wc` or `tail`. The prompt says when `exec` beats individual tools: when the next steps are already known.
- [x] `apply_patch(patch)`: many files in one call, in Codex's patch format (Add / Update with optional Move / Delete
      sections, `@@` hunks with ` `, `-`, `+` lines, `*** End of File`, an optional heredoc wrapper). Lines are found
      exactly, then ignoring trailing whitespace, then surrounding whitespace, then typographic punctuation; unchanged
      lines keep the file's text and line endings. All new content is worked out first and each file is checked to be
      unchanged right before it is written, so a patch that doesn't apply writes nothing; if a write fails midway, the
      result lists what was already changed. Adds over an existing file get the `write_file` guard. Approvals, always-allow,
      team file scopes, `AGENTS.md` loading, the read ledger and syntax checks treat every file it names
- [x] The model can group independent calls or make them separately. Up to four reads and searches can overlap.
      Responses Lite accepts one top-level call. The Responses API request omits reasoning summaries and retains
      the selected effort and encrypted reasoning replay.
- [x] Fewer output tokens: where the Responses API takes custom tools (OpenAI's GPT-5 on), `apply_patch` and `exec` are
      freeform, so patches and scripts are written raw instead of as escaped JSON strings; history keeps them as
      ordinary tool calls and each request writes them, and their outputs, in the form it offers the tool in. Syntax
      checks show the model only failures and the check that clears one. The prompt asks for small in-place hunks
- [x] `exec(code)` runs QuickJS without direct filesystem, network or process access. Each tool call goes through
      refusal, approval, undo and feedback. A declined call stops the script. `Promise.all` can overlap independent
      reads and searches. `store` and `load` persist between scripts. The result includes `text()` output, a list
      of calls and edit diagnostics even when the script omits them.
- [x] Long-running and interactive commands, with one extra tool. `bash(command, wait_ms, tty)` returns when the
      command ends or its wait does; then it keeps running as a numbered process. `process(id, input, wait_ms,
      stop)` returns its new output and status, types into it, or stops it.
      - A thread per command reads its output, so a background job can still write after its shell exits.
      - Each command gets its own session without serane's terminal, so it can't prompt there. Stopping it finds the
        jobs in other process groups: SIGTERM, up to 2 s, then SIGKILL. It isn't reaped until its output closes,
        so its pid can't have been reused. Programs that start their own session (daemons) are left alone, and so
        are redirected jobs (`cmd > log &`) whose command has ended.
      - `tty` runs it in a real terminal (`TERM=dumb`, 120x40). Output becomes plain text; there is no terminal
        emulator, so no full-screen programs. serane refuses lines that the terminal would silently cut short.
      - Outside a terminal too, escape sequences go and a line redrawn with `\r` keeps its final state (`\r\n` stays).
        Three or more identical lines become the line and a count, when that is shorter. Past 10,000 characters the
        result keeps the first and last 5,000 (the end starting at a line), plus up to 40 distinct lines (2,500
        characters) from the middle that mention an error, failure, warning, panic, exception or traceback.
      - Output past 10,000 characters, and all output of processes, is saved in a private temporary folder: the
        first 16 MB, then the most recent 1 MB. Logs are kept for running processes and the last 20 that ended,
        and deleted on exit. Reading them doesn't ask, unless a link leads out of the folder.
      - Starting a terminal and every input need approval and can't be remembered. The approval shows the process,
        the last line it printed, control keys, and whether Enter is pressed. Checking and stopping don't ask.
      - The model hears about a process that ended on the next tool result or prompt, with the end of its output
        if it failed. After compaction or a refused turn it gets the list again.
      - At most 16 run at once. They stop when an interactive serane exits, on `/clear`, and on SIGTERM, SIGHUP (and SIGINT for
        `serane acp`). Ctrl-C stops the command being run, but only the wait for a process. If serane is killed with
        SIGKILL they are left running. After a single prompt they are left running too, with a small helper process
        that keeps copying their output to their logs, unless they have a terminal or the run was interrupted. `/ps` and `/stop <id>` are for the user.
- [x] Persistent shell: a `tty` process running `bash` keeps its folder and variables
- [x] `serane acp` loads the login shell's environment at startup, since apps started from the Dock or a desktop
      have a bare PATH. The shell runs once from the home folder (so no project hooks run) in its own session,
      for at most 5 s, or 2 s more for login files only. The editor's variables win; its own PATH entries
      come first, then the shell's. Providers' keys and addresses are all taken or all left, so a key from the editor
      can't be sent to an address from a startup file. If the shell doesn't answer, serane warns and continues.
- [x] `web_search` / `web_fetch` for every provider, through Exa's hosted server (`WebBackend` in `src/web.hpp`)
- [x] `serane ssh`: a temporary serane on a Linux server, with credentials added by a relay on the user's computer (`src/relay.hpp`)
- [ ] `todo` tool (plan list rendered in the UI and sent as ACP `plan`)
- [ ] `ask_user` tool (multiple-choice questions to the user)
- [ ] Image input: paste/drag images and `read_file` on PNG/JPEG returns an image block
- [ ] Notebook-aware edits (.ipynb)
- [ ] LSP bridge (optional): diagnostics after edits, go-to-definition for the model

## Phase 4 — safety

- [ ] Sandboxed `bash`: Seatbelt profiles on macOS (`sandbox-exec`), Landlock + seccomp on
      Linux; modes `read-only`, `workspace-write`, `full-access`; network on/off
- [x] Read-only bash allowlist runs without approval (ls, rg, grep, find without -exec/-delete, git
      status/diff/log/show, ...), quote-aware. `split_commands` splits at `|` `||` `&&` `;` and newlines, and every
      part must be read-only. Background `&`, `<`, `` ` ``, `$(`, unquoted backslashes, newlines in quotes and
      redirections other than to `/dev/null` or between stdout and stderr ask, as do unquoted `$` / `{` and programs outside `/bin` and `/usr/bin` when given by path (`./ls`)
- [x] Options are allowlisted per program (`safe_options` in `tools.cpp`): an unknown option asks, so
      `sort -o`, `uniq in out`, `rg --pre`, `fd -x` and the like always do. So do unquoted globs that could
      expand to an option (`rg foo *`; `src/*.cpp` is fine, except for git and uniq, where any unquoted glob
      asks), variables in double quotes, and unquoted non-ASCII text. `ag` and `shasum` always ask. Programs
      are still found on the user's `PATH`, which is trusted. To add an option, show on macOS and Linux that
      it can't write or run anything, and add a test to `test_read_only_options`.
- [x] `sed` runs only with scripts of line numbers, `$` or plain `/patterns/` and the commands `p`, `d`, `q` and `=`
      (`sed_only_prints`): others can write files or run programs. `cd` runs only to the workspace's absolute path,
      so later relative paths are checked against the right folder. Tests: `test_read_only_chains`.
- [x] git runs unprompted only when the repository's config has nothing but known-harmless keys (filters,
      textconv etc. run programs even for `git status`) and there are no submodules; read-only commands also
      run with fsmonitor, hooks, index writes and network off for git
- [x] "Always" remembers the exact command, except for `git add …` and `git commit …`. Other programs'
      arguments can run code (`bash -c`, `npm test --script-shell`, `go test -exec`). Chained commands are
      always remembered exactly, also ones that start with `git add` or `git commit`.
- [x] For `write_file`, `edit_file` and `apply_patch` (every file it names), "always" covers that tool on ordinary files in the workspace, checked again
      for each call (`ordinary_write`). Links are followed the way the write does (`follow_links`), so a link to a
      missing file can't create one outside. Anything outside, hidden (`.git`, `.mcp.json`, `.vscode` …), secret,
      hard-linked or not a regular file asks, existing or not, with no "always". So does every write if the workspace
      contains the home folder, or is in a `.git`, `.serane` or `.serane` folder. This isn't a sandbox: another process
      could still change a path between the check and the write.
- [x] Reading outside the workspace (after following symlinks) or reading a file that usually holds secrets
      (`.env`, keys, `.ssh/` …) asks, for `read_file` and for auto-approved commands that name one; so do
      `jq` and `ps` forms that can print environment variables. Downloaded dependency and toolchain source
      (`dependency_source`) doesn't ask, unless the file usually holds secrets or a link leads elsewhere; project
      instructions still can't come from there. This isn't a sandbox: `grep -r` or `git diff`
      can still show a secret file they weren't given by name.
- [x] Child processes don't get providers' API keys. `spawn_child` removes them unless `keep_keys` is set, so a new
      launcher is safe by default. Only `serane -a` agents and their sign-in set it. The login shell gets them as explicit
      `env`, since startup files may check them. The user can name keys to pass on in `SERANE_PASS_KEYS`, and an MCP
      server's `env` still works. Addresses (`*_BASE_URL`) and other variables are passed on. This isn't a sandbox:
      commands run as the same user, so they can read files and serane's starting environment (`ps eww` does on macOS; `/proc` is untested).
- [ ] Persistent permission rules with wildcards: `bash(git status*)`, `edit(src/**)`, `mcp__github__*`;
      allow / ask / deny; user + session scopes
- [ ] Auto mode: a cheap reviewer model (e.g. Haiku) classifies risky actions, with quoted
      evidence checked against the command
- [ ] Secret scrubbing in tool output; enforce secret-file rules for all commands (needs the sandbox)
- [x] Undo (`undo.cpp`): `/undo`, `/redo` and `/restore`, also as `serane undo` etc. and with `serane -a`. Files are saved
      before each prompt, before and after each call that may change something, and after a turn that leaves processes
      running. With `serane -a`, only around turns. A save is a commit in a repository of serane's own per project.
      - The project's repository is only read. Saving uses plumbing (`update-index --stdin` from serane's own list), not
        `git add`, which fails on repositories inside the project. `info/attributes` overrides every
        `.gitattributes`, so nothing is converted and no filter runs. Only serane's git configuration is used to save.
      - git only keeps the executable bit, so unusual permissions are saved with the files (`kMeta`). A file that is put
        back is never readable by others in the meantime.
      - Every save lists what it left out. A file missing from a save is only deleted if that save would have had it:
        a folder that stops being ignored looks new, but its files aren't. Once saved, a file stays saved, even if
        it is ignored later.
      - Before anything is put back, the current files are saved, or nothing is done. Each file must still be as it
        was saved (type, permissions, size, times including ctime, inode) and its parents must be real folders. Removals don't
        follow links, only empty folders are removed, and a file that has just appeared isn't replaced. There is still a moment between
        the check and the change.
      - The save after a change runs in the background (`undo_queue.cpp`), as the model's next reply takes longer. It's
        waited for before anything else may change files, before undoing, and at the end of the turn.
      - Undo takes a turn's own saves and puts back the files they changed, unless something else changed them in
        between or since. Turns with nothing left to undo are skipped. A restore counts as a turn.
      - Where branches, tags and the stash pointed is saved, to report it. serane doesn't change them.
      - A project's saves are used by one serane at a time (`flock`). If serane is killed, the next save has what it had done.
      - On a project with 5,890 files, the first save took about 3 s, and each command that changed files took about 0.1 s more.
      - Each project's saves note which folders turns that changed files ran in (`from-*`). If a folder's root has changed
        since, `Undo::elsewhere()` finds the saves with its last turn. It doesn't just look in the folders above, as
        that could undo another project's turn.
      - Variables such as `GIT_DIR` and `GIT_WORK_TREE` are unset to find and list the project, so they can't make serane
        save another one. A repository that is only found through them isn't used: its ignore rules and refs aren't read.
      - On disks that ignore case (checked on macOS), files are saved under their names on disk, because git goes on
        listing an old name if only its case has changed. Only ASCII letters are compared.
      - `undo_test.py` checks this.
- [x] Undo: saves are packed and limited (30 days, 1 GB per project, 5 GB in all; `SERANE_UNDO_DAYS` and `SERANE_UNDO_GB`)
      - After a turn that changed files, `Undo::tidy()` checks whether cleaning up is due: once a day, over 50 MB or 2,000 unpacked
        objects, or over the limit. It then runs `serane undo-cleanup` in its own session, so it outlives serane.
      - Dropping the oldest saves writes git's `shallow` file. No commit is rewritten, so ids stay the same. Nothing is deleted until
        git lists exactly the saves that should be left; if not, the cut is taken back. `Undo::cuts()` never
        splits a turn, or a turn from its undo or redo. How much a cut leaves is measured first, without making it.
      - `git gc --prune=now` deletes anything no save needs, so it must never run while something is being saved. It has the lock's
        open file as its input, so it keeps the lock even if serane is killed. There is no commit-graph, as it would
        still list the dropped saves.
      - Cleaning up stops within about 50 ms when another serane wants the lock (`wanted`). Turns that follow closely
        could stop it every time, so at twice the limit it has to finish. If the latest 5 alone are over the
        limit, it isn't tried again until they have grown by a quarter.
      - Another project's saves are only deleted with their lock. They are renamed first, so half of them is never
        used, and whoever gets the lock checks that it is still the one in the folder.
- [ ] Undo: save ignored folders that aren't dependencies or build output
- [ ] Saved conversations have no limit yet (see Phase 2)
- [ ] Undo: rewind the conversation together with the files

## Phase 5 — extensibility

- [~] Plugins: folders that bring everything below, so the binary stays small (see [docs/plugins.md](docs/plugins.md)).
      Code runs in the plugin's own processes, never in serane's. A kind of contribution is one loader in `plugins.cpp`
  - [x] Stage 1: `plugin.json`, skills, commands with arguments, MCP servers, `serane plugin add | list | remove`,
        `/plugins`. A project's plugins are approved by a digest of all their files, so any change asks again. The system
        prompt and tool list are the same with and without plugins; skills are listed in a note, by name and description
  - [x] Stage 2: hooks (`session_start`, `user_prompt`, `pre_tool`, `post_tool`, `stop`) answered by the plugin's running
        server. They can block or ask, never approve, and a `pre_tool` hook that fails blocks. They also cover reads
        that start early, MCP calls from bash, child agents, and messages sent during a turn
  - [ ] Stage 3: a TypeScript SDK, questions to the user, saved plugin state
- [ ] Loose skills and commands, without a plugin: `.serane/skills`, `.claude/skills`, `.agents/skills`, `.serane/commands`
- [ ] Team mode (off by default; `--team`, `SERANE_TEAM`, `team.json`): an orchestrator delegates to parallel child
      agents with their own context and tool subsets. Built-in roles are `orchestrator` (also reviews) and `worker`;
      users add their own roles and assign each a provider and model. Scoped workspace access and completion
      delivery; see [the subagent architecture spec](docs/subagents.md)
  - [x] Stage 1: blocking `run` groups, `team.json` roles, `serane team` and `/team`, tool and file limits, approvals
        relayed to the main thread, undo and change notes around the group (`roles.cpp`, `task_group.cpp`)
  - [x] Roles done by another agent over ACP (Claude Code, Codex, Grok...), in a private copy of the project from which only
        the task's files are taken back (`agent_task.cpp`, `project_copy.cpp`)
  - [x] Setting up the team in a session: `/team` (`team_dialog.cpp`, `team_file.cpp`)
  - [ ] Stage 2: background groups and wake-up; team mode in `serane acp`
- [ ] MCP server mode (`serane mcp`): expose serane's tools to other agents
- [ ] Library build (`libax`): C API for embedding the agent core

## Phase 6 — terminal UX

- [ ] Line editor (no readline dependency): history, multi-line, Ctrl-R search, paste
      detection, `@file` completion, `/command` completion
- [ ] Markdown rendering in the terminal: code blocks with syntax colors, lists, tables
- [ ] Diff rendering for edits (colored, side-by-side when wide)
- [ ] Status line: model, effort, context %, cost, cwd, git branch
- [x] Messages while a turn runs (`composer.cpp`), in serane and `serane -a`: Enter queues, Ctrl-S sends now, Up takes back.
      - Messages join the history only when every tool call has a result, as their own user message (kind `message`),
        and only before a request. If the API rejects one, it is removed. After the last reply they are the next prompt.
        Commands wait for the turn to end, and messages queued after one stay behind it.
      - Sending now (`Frontend::send_now`) is separate from cancelling, which kills commands. It interrupts a reply or
        a retry, but not compaction. The unfinished reply can't be kept (its thinking is unsigned), so a note says what
        the user had seen. Commands become processes, calls that haven't started don't run, and others finish first.
      - Only a turn that ends normally, or one that was cut short to send now, sends the queue. Otherwise it goes back
        in the box. A draft stays there when a turn ends. The queue is only in memory until it is sent.
      - The box is below a scroll region, so output, scrollback and selection work as usual. Its thread is the only
        reader of stdin, and is stopped before an approval is shown. With `serane -a`, once a turn is cancelled, every
        approval the agent asks for is answered `cancelled`. Ctrl-Z, SIGTERM and SIGHUP put the terminal back.
      - Its editor only types at the end. The full line editor should replace it, and the prompt between turns.
      - `queue_test.py` checks this on an emulated terminal, including what is shown.
- [ ] Esc to interrupt, double-Esc to rewind
- [ ] Interrupting a reply can take a second, because libcurl only checks that often while no data arrives
- [ ] Notifications on turn end (terminal bell / OSC 9 / OSC 777)
- [x] Telling the terminal what serane is doing and how to resume it (`terminal_host.cpp`, `session_status.cpp`): OSC 7501 and
      OSC 7577, for Rex. `SessionStatus` turns what a session does into reports, and a `TerminalHost` sends them, so another
      terminal needs only another host.
      - Sequences go through `Term::report`. While the pixel interface draws, its thread writes them between frames.
      - `OSC7577_TOKEN` leaves the environment at startup, before any thread or child, so commands can't register one.
      - Quitting clears the resume record. Losing the terminal (SIGHUP, SIGTERM) doesn't: that is when it's needed.
- [x] Split panes in Rex, as a plugin (`plugins/rex`): `/pane`, `/diff`, two tools and a skill. For it, plugins can answer commands
      without the model, and ask which processes there are (`repl_plugins.cpp`)
- [ ] Themes respecting `NO_COLOR`, light/dark detection

## Phase 7 — providers and platforms

- [x] Model switching mid-session (`/model`), across every connected provider: another provider's model takes over as `/handoff`
      does (`model_list.cpp`, `repl_models.cpp`)
- [x] Connecting providers in a session (`/login`, `/logout`): keys are checked, then kept in `~/.serane/keys.json` with mode 0600
      and never put in the environment. A session can start with no provider, and asks for one (`connect.cpp`)
- [ ] Per-message effort
- [ ] Claude on Bedrock / Vertex / Foundry endpoints
- [x] Responses API (`responses.cpp`): OpenAI, xAI, Vercel AI Gateway, OpenCode, or any server that has it
      (`OPENAI_BASE_URL`). Requests are stateless (`store: false`). Output items, with their encrypted reasoning, are
      sent back unchanged. After a model change, earlier reasoning is left out, as the new model may not be able to
      read it. Images from tools follow in a user message, since not every provider takes them in results. Schemas
      are sent with `strict: false`, so optional fields stay optional
- [x] Compaction on these providers: the model writes the summary as an ordinary reply that isn't shown, and it goes
      first in the history as an `<serane-note>`. Otherwise it works as it does for Claude
- [x] Choosing a provider (`provider.cpp`): `-s`, `SERANE_PROVIDER`, the one last chosen in a session, Anthropic if it has a key,
      or the only one set up.
      serane never guesses between several. `serane models` lists a provider's models
- [x] Sign in with ChatGPT (`chatgpt.cpp`), as documented at developers.openai.com/siwc/token-sharing-open-source:
      a public client registered at the first sign-in, PKCE, a callback on 127.0.0.1 checked against `state`, and
      the ID token's signature (RS256, against OpenAI's keys), issuer, audience, nonce and expiry. The session is
      saved atomically, mode 0600. Refresh tokens work once, so refreshing holds a file lock. Nothing is kept unless
      the user allowed plan use. `SERANE_TEST_CHATGPT` replaces OpenAI's server in tests, and only with 127.0.0.1
- [x] `provider_test.py` covers this against mock servers, with real RSA signatures (it needs `openssl`)
- [ ] Try `serane login` and each provider's API for real. So far only the model lists and starting `serane -a grok` and
      `serane -a opencode` have been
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
