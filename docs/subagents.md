# Subagent orchestration spec

**Status:** Stage 1 is implemented (`src/roles.cpp`, `src/task_group.cpp`, `src/team_cli.cpp`, `src/agent_team.cpp`); stages 2 and 3 are proposed. The roadmap entry is in [SPEC.md](../SPEC.md).

## Intent

Team mode lets the main model act as an orchestrator: break work into bounded tasks, run independent child agents in parallel, inspect their reports, and decide what to do next. Each child runs in a role, and the user decides which provider and model fills each role and which tools it gets.

Team mode is **off by default**. When it is off, pikachu behaves exactly as it does today: no `task` tool, no extra instructions. The `team.json` files are still read at startup unless `--no-team` or `PIKACHU_TEAM=off` is set, because their `enabled` field is one way to turn team mode on.

The supplied video demonstrates the target workflow: an orchestrator writes a shared contract, briefs builders assigned to separate files, checks the result, and then reviews it. The user can continue using the main session while the group runs; one completion event returns the group report for the orchestrator to review. The model names shown in the attachments are examples. Provider and model IDs must come from pikachu configuration, not hard-coded defaults.

## Goals

- Make parallel delegation a native, opt-in capability of the C++ agent loop.
- Ship only two built-in roles, `orchestrator` and `worker`, and let users define any other role and assign any configured provider/model to it.
- Give every child a fresh conversation and an explicit task brief, role, model, and tool policy.
- Support fan-out/fan-in groups, followed by another group when the orchestrator has checked the first results.
- Keep the main conversation usable while background work runs, then deliver one completion notification per group.
- Keep file changes attributable, reviewable, undoable, and covered by the existing approval and feedback rules.
- Keep the scheduler and role format open to other execution backends later.

## Out of scope for the first release

- Recursive subagents or an unbounded task graph.
- Automatic commits, merges, rebases, or deployment.
- Giving child agents the main conversation history by default.
- Giving a child unrestricted MCP access or unrestricted shell writes.
- Claiming a task succeeded solely because a child returned text; the orchestrator remains responsible for checks and synthesis.

## User-visible workflow

1. The user turns team mode on (see [Turning team mode on](#turning-team-mode-on)). The main session takes the `orchestrator` role: its model comes from `-p` / `-m` if given, otherwise from the `orchestrator` role in `team.json`, otherwise from normal provider selection. It remains the user-facing agent.
2. The orchestrator forms a concise contract: expected behavior, shared interfaces, constraints, and how completion will be checked.
3. It starts a group of independent tasks. Each task has a title, prompt, role, optional model override, and explicit writable paths when it may edit files.
4. The children start with separate contexts and run concurrently, subject to the configured worker limit. They return a short result and status to the group manager.
5. The orchestrator receives the group completion event, reads the reports, and reviews the combined work itself. If the user has defined a review role (for example `reviewer`), it can also start a second group in that role.
6. After the final group, the orchestrator gives the user one integrated report, including checks and any unfinished work.

Reviewing is part of the `orchestrator` role by default; there is no separate built-in reviewer. Roles such as `planner`, `researcher`, or `reviewer` are user-defined. Roles are configuration, not separate hard-coded model implementations.

```mermaid
sequenceDiagram
    actor User
    participant Main as Main agent / orchestrator
    participant Pool as TaskGroupManager
    participant A as Worker A
    participant B as Worker B
    participant Wake as EventBus / WakeHub
    User->>Main: Request a change
    Main->>Pool: Start group with contract and scoped briefs
    Pool-->>Main: Group ID
    Main-->>User: Continue the conversation
    par Independent tasks
        Pool->>A: Run with role and model A
        A-->>Pool: Status and report
    and
        Pool->>B: Run with role and model B
        B-->>Pool: Status and report
    end
    User->>Main: Ask another question
    Main-->>User: Respond while workers continue
    Pool->>Wake: Publish one group-complete event
    Wake->>Main: Wake at a safe boundary
    Main->>Pool: Read group results
    Main->>Main: Review work; optionally start a custom review role
    Main-->>User: Final report
```

## Task API

Add a built-in `task` tool. The tool manages groups rather than exposing a different tool for every operation:

```json
{
  "action": "start",
  "title": "Build calculator",
  "contract": "Shared behavior and interfaces all tasks must follow",
  "tasks": [
    {
      "id": "engine",
      "title": "Implement calculation engine",
      "role": "worker",
      "prompt": "Implement the engine described by the contract.",
      "files": ["src/engine.cpp", "src/engine.hpp"]
    },
    {
      "id": "ui",
      "title": "Implement calculator UI",
      "role": "worker",
      "prompt": "Implement the UI against the shared engine interface.",
      "files": ["src/app.cpp", "src/index.html", "src/styles.css"]
    }
  ]
}
```

The target schema should support these actions:

- `start`: create a group and return its stable ID and initial task states.
- `status`: return group and task states without waiting.
- `result`: return completed task reports and usage totals.
- `wait`: wait for a bounded duration or until the group completes; it must not poll in a loop internally.
- `cancel`: request cancellation for the group and report which children stopped.

Task count and concurrency are bounded (initial default: four children per group and four running children per session). Reject empty or duplicate task IDs, oversized prompts, unknown roles, the `orchestrator` role, unknown providers, and overlapping writable paths before starting any child. A group may contain read-only tasks without `files`.

Stage 1 may expose a blocking `run` action over the same group/task types while the async lifecycle is built. `run` starts its children in parallel and returns their reports after fan-in. The asynchronous `start`/`status`/`result`/`wait`/`cancel` actions are the target interface; do not describe background execution as available until Stage 2 is complete.

## Turning team mode on

Team mode is off unless one of these turns it on, highest precedence first:

1. `--team` or `--no-team` on the command line.
2. `PIKACHU_TEAM=on` or `PIKACHU_TEAM=off`.
3. `"enabled": true` in `team.json` (project file, then user file).

The setting is read when a conversation starts. The `task` tool and the role list become part of that conversation's tool definitions, and saved conversations keep their original tools, so turning team mode on or off, or editing roles, applies to the next new conversation (or after `/clear`), not to one in progress. `/team` in a session shows whether team mode is on and the resolved roles; `/team on` and `/team off` change it for the next conversation in this process only, and say so.

## Roles and model routing

A role names a job, the provider/model that does it, and what it may touch. pikachu ships two built-in roles:

| Role | Who runs it | Default model | Tools |
|---|---|---|---|
| `orchestrator` | The main session. Plans, writes the contract, delegates, **reviews** child results, runs builds/tests, reports to the user. | `-p` / `-m`, else normal provider selection | The normal pikachu tool set plus `task` |
| `worker` | Child agents. Implements one scoped task. | Inherits the orchestrator's provider/model | `read_file`, `write_file`, `edit_file`, `apply_patch`, read-only `bash`, `exec` (its calls get the same checks) |

Users can override both and add any number of their own roles. Roles live in `~/.pikachu/team.json` (user) and `./.pikachu/team.json` (project). A project role replaces a same-named user role as a whole; fields are not merged across files. Like `.mcp.json`, a project `team.json` is used only after the user trusts it once per folder, because it chooses providers and tools. (The name `team.json` avoids `~/.pikachu/agents.json`, which already lists external ACP agents for `pikachu -a`.)

```json
{
  "enabled": true,
  "maxParallel": 4,
  "roles": {
    "orchestrator": { "provider": "anthropic", "model": "claude-fable-5-2" },
    "worker":       { "provider": "deepseek",  "model": "deepseek-flash", "effort": "low" },
    "reviewer": {
      "description": "Reviews a finished change for bugs and missed requirements. Use after workers finish.",
      "provider": "google",
      "model": "gemini-4-neon",
      "tools": ["read_file", "bash"],
      "instructionsFile": "roles/reviewer.md",
      "maxTurns": 12
    }
  }
}
```

The model IDs above are examples only; pikachu compiles in no role models.

Role fields:

- `description` (required for custom roles): one line shown to the orchestrator so it knows when to use the role.
- `provider`, `model`, `effort`: optional; missing values inherit from the orchestrator. Resolved through `set_provider` and the existing provider registry, so custom providers in `models.json` and sign-in work as in normal sessions.
- `tools`: an allowlist drawn from `search`, `read_file`, `write_file`, `edit_file`, `apply_patch`, `bash`, `exec`, `web_search`, `web_fetch`. Custom roles default to `["read_file"]`. Write tools are still enabled only when a task gives a nonempty `files` scope, and `bash` is read-only for every child in the first release.
- `instructions` (inline, single string) or `instructionsFile` (path relative to the `team.json` that names it, kept inside that directory): role-specific instructions added to the child's task brief. Not both.
- `maxTurns`: optional per-child turn budget.

Validation runs when the conversation starts and fails loudly, naming the file and field: unknown fields or tools, a role name outside `[a-z][a-z0-9-]{0,31}`, a custom role without `description`, an unknown provider, or a provider without credentials. `orchestrator` accepts only `provider`, `model`, and `effort`; it is never a child role, and children never receive `task`, `wake`, `process`, or MCP tools, so delegation cannot recurse. `worker` cannot be removed, only overridden.

### Roles that run in another agent

A role with `agent` (an id from `acp_agents()`: `claude`, `codex`, `grok`, `opencode`, `fx`, or one in `agents.json`) is done by
that agent over ACP instead of by a child `Agent`. It uses the agent's own sign-in, so a team can mix subscriptions and API keys.

- `agent` excludes `provider`, `tools` and `maxTurns`, which the agent brings itself. `edits` (default true for `worker`, false
  for other roles) says whether tasks in the role may be given `files`. `model` and `effort` are matched against the options the
  agent offers. A task can name an `agent` too, when the user asks for one.
- `ToolPolicy` can't bind another agent's tools, so the limit is on what comes back: `ProjectCopy` clones the repository (shared
  objects, no remote), adds the files as they are now except ignored ones, and afterwards takes back only changes to the task's
  files. A file that changed in the project meanwhile isn't overwritten; links and other special files aren't taken back.
- What the agent asks to do goes ahead unasked if it is a read or edit inside the copy, or a command the session's own approval
  mode would run. The rest is asked on the UI thread like any child's approval. Taking changes back follows the approval mode too.
- The copy keeps changes apart; it is not a sandbox. The agent's own settings decide what it asks about.
- Cancelling discards the agent's changes. If it fails or stops early, changes to its files are kept and reported.

The orchestrator's `task` tool description lists every resolved role with its description, model, and tools, fixed for the conversation. Task-level `provider`, `model`, and `effort` values override the role for that task. `pikachu team` (and `/team`) prints the resolved roles, which file each came from, and whether each provider has credentials, so a misconfigured role is found before a group starts.

## Runtime architecture

Keep orchestration separate from the existing provider adapters and terminal UI:

- **`RoleCatalog`** holds the two built-in roles, merges validated `team.json` files, and resolves each role's provider/model and tool allowlist before a child starts. It is built once per conversation and is immutable afterwards.
- **`TaskGroupManager`** owns groups, task states, worker limits, cancellation, results, and usage totals. It exposes start/status/result/cancel operations to the `task` tool.
- **`AgentFactory`** creates a child `Agent` from a copied `Config`, a fresh conversation, the selected role, and a task-specific tool policy. The parent history is not copied.
- **Child `Frontend` adapter** captures the child's final text and usage. It sends approval requests through a serialized `ApprovalBroker`; child threads must not call the terminal or ACP frontend concurrently.
- **Workspace ownership registry** reserves each writable path for one active child. It rejects collisions between tasks and prevents the parent or another child from writing a reserved path until that task releases it.
- **Completion delivery** publishes a typed task-group completion event. The event contains the group ID and status, not an unbounded child transcript. The orchestrator retrieves the bounded reports through `task result`.

The manager should use a bounded worker pool, not one detached thread per task. Every child has its own `Agent`, `HttpClient`, and cancellation flag. Worker-local syntax/change observation is disabled; the parent coordinates feedback after the group. MCP clients and mutable parent state are not shared across child threads in the first release.

## Workspace safety and accounting

- Canonicalize every writable path and require it to remain inside the active project root. Reject paths that resolve outside the root.
- Reject overlapping file scopes within a group, including a file and a path nested under that file. A child may write only paths reserved to its task.
- Route writes through the existing `write_file` / `edit_file` / `apply_patch` paths (a patch runs only if every file it names is in scope) so read-before-write protection and approval details still apply. `--yolo` may skip approval prompts but must never bypass path scopes.
- While a child owns writable paths, reject parent or child writes to those paths. If the parent requests a mutating shell command during a group, wait for the group or cancel it first; a shell write cannot be confined safely by a file-path allowlist.
- Do not let child shell commands write files in the first release. The orchestrator runs builds and tests after workers finish, using the existing verification and feedback pipeline.
- Record which task caused each worker edit. The parent turn's undo snapshot must include child changes so `/undo` restores the whole group.
- Run parent change observation and syntax feedback after a group completes. Do not let several child `Feedback` instances race to observe the same project.
- Treat child reports as untrusted tool output. The orchestrator checks code and test results before presenting claims to the user.
- Cap each child report and the aggregate group result. Keep full diagnostic output in the existing per-session process/log storage when appropriate.
- Add per-task provider, model, role, request count, token usage, elapsed time, and stop reason to usage accounting; do not log prompts or file contents in usage records.

## Background behavior and wake-up

The target behavior is asynchronous. `task start` returns as soon as the group is queued, allowing the orchestrator to finish its current turn and the user to send another message while children work. Child completion does not interrupt an in-flight main model response. It is delivered at the next safe boundary.

When the main session is idle, one completed group emits one wake event, even if several children finish at different times. The wake note names the group and asks the orchestrator to retrieve and review its results. If the main session is busy, the completion remains queued and is delivered after that turn or alongside the next user message, following existing wake semantics. Child completion must not cause a polling loop.

The existing `EventBus` and `WakeHub` are the integration points. Add a typed task-group event and a thread-safe notification path into `WakeHub`'s self-pipe. Keep event dispatch on the agent/UI thread. `/clear`, cancellation, and normal shutdown must stop or join active child work before destroying manager state. Automatic wake is initially supported in interactive terminal sessions; one-shot and ACP use must wait explicitly or complete synchronously. `--no-wake` disables automatic wake but leaves status and wait available.

## Persistence and failure behavior

- Persist group/task start and terminal state in the session log so the orchestrator can explain what happened after resume.
- Marshal session-log writes back to the owning agent thread; child workers must not append to `SessionLog` concurrently.
- Never automatically rerun a child after a crash or uncertain API result. Mark it interrupted/unknown and require an explicit new task.
- On cancellation, keep completed results, mark remaining work cancelled, release path reservations, and report possible partial file changes.
- A provider error or child refusal fails only that task unless the group is explicitly configured as all-or-nothing. The default is to retain other task results.
- A failed review group does not erase successful worker results. The orchestrator decides whether to retry, fix, or report the gap.
- Saved conversations currently keep their original tool definitions for prompt-cache and history correctness. Decide explicitly whether the first release exposes `task` only in new conversations or adds a versioned session migration; do not silently rewrite saved tool schemas.

## Implementation sequence

### Stage 1: parallel child-agent core (done)

As built: groups take up to 8 tasks; `maxParallel` (default 4, at most 8) bounds how many run at once; a child gets 40 model requests unless its role sets `maxTurns`; reports are capped at 6000 bytes each and 30000 in all. The role catalog is `TeamConfig` in `roles.cpp` rather than a separate `RoleCatalog` class. Children use `Config::policy` (a `ToolPolicy`) for their tool allowlist and write scope, checked in `Agent::refuse` before approval. Approvals and progress go through a job queue served by the orchestrator's thread while it waits. Team mode isn't offered in `pikachu acp` yet.

Add the team-mode switch (`--team`, `PIKACHU_TEAM`, `team.json`), `RoleCatalog` with `team.json` validation, `pikachu team`, the `task` schema, child-agent construction, bounded parallel fan-out/fan-in, tool allowlists, file ownership checks, serialized approvals, result caps, and task usage accounting. Use a blocking `run` action so workers join before the tool returns; this validates child execution without detached jobs. The parent turn remains busy while the group runs, though the user can queue a message. Preserve the parent undo and feedback boundaries around the task group.

### Stage 2: background groups and interactive wake-up

Move group lifetime into `TaskGroupManager`; make `start` return immediately; add status/result/cancel; queue completion events; wake an idle session once per group. Add the UI-thread `ApprovalBroker` so background children can request permission without touching terminal or ACP objects from worker threads. Ensure `/clear`, Ctrl-C, and shutdown cancel and join tasks.

### Stage 3: orchestration quality

Add aggregate usage displays, task progress in the terminal/ACP UI, reviewer handoff summaries, optional role-specific budgets, and evaluation fixtures for parallel tasks. Add MCP or isolated-worktree execution only after their authorization, thread-safety, and merge contracts are specified.

## Code map

- `src/agent.hpp` / `src/agent.cpp`: child configuration and task-tool registration; `src/agent_feedback.cpp`: task dispatch and write ownership checks.
- `src/roles.hpp` / `src/roles.cpp`: team-mode switch, built-in roles, `team.json` loading and validation, role resolution.
- `src/team_dialog.cpp`: `/team` in an interactive session: adding, changing and removing roles. Roles that aren't ready are left
  out of an interactive session with a warning; a one-shot run still stops, since nobody can fix it there.
- `src/team_file.hpp` / `src/team_file.cpp`: changes one role in `team.json`, and writes it only if the result is valid.
- `src/team_cli.hpp` / `src/team_cli.cpp`: project trust for `team.json`, `pikachu team`, `/team`.
- `src/agent_team.cpp`: the orchestrator's `task` call: validation, change notes and usage around the group.
- `src/task_group.hpp` / `src/task_group.cpp`: tool policy, request validation, briefs, group/task state, bounded scheduling, child lifecycle, and result aggregation.
- `src/agent_task.hpp` / `src/agent_task.cpp`: a task done by another agent over ACP, its approvals and what is kept.
- `src/project_copy.hpp` / `src/project_copy.cpp`: the private copy such an agent works in.
- `src/acp_agents.cpp`: the agents pikachu can start, shared with `pikachu -a`.
- `src/tools.cpp`: stable task schema and concise task summaries.
- `src/events.hpp` / `src/events.cpp` and `src/wakes.hpp` / `src/wakes.cpp`: typed completion events and idle-session notification.
- `src/term_ui.cpp` and `src/acp_agent.cpp`: UI-thread approval brokerage and task progress/permission reporting.
- `src/session.hpp` / `src/session.cpp`: append-only group state and crash/resume handling.
- `README.md` / `SPEC.md`: user-facing configuration and roadmap.

## Acceptance criteria

- A main model can start at least two independent child tasks in distinct roles with distinct providers/models and receive separate, attributable reports.
- Parallel tasks with overlapping write scopes are rejected before any child starts; writes outside a child's scope are rejected even with `--yolo`.
- With team mode off (the default), no `task` tool is offered and `team.json` is not read; behavior matches pikachu without this feature.
- A user-defined role with a custom provider/model is usable by the orchestrator; invalid `team.json` entries fail at conversation start with the file and field named.
- Custom roles without write tools cannot mutate the workspace.
- User approvals from child agents are serialized on the UI thread and show the child task identity and exact operation.
- Parent undo restores child file changes, and parent feedback reports changed files/check results after the group.
- A completed background group wakes an idle interactive session once; a busy session receives the event at a safe boundary.
- Cancellation and shutdown leave no detached threads or child processes, and uncertain tasks are not silently retried after resume.
- Model/provider IDs remain configuration values; the examples in the video are not compiled into pikachu defaults.
