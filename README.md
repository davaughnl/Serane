<div align="center">

<img src="docs/assets/logo-readme.png" alt="serane" width="300">

**A small native coding agent for your terminal.**

Bring any model. Undo its file changes. Spend fewer tokens getting there.

[GitHub](https://github.com/davaughnl/Serane) &nbsp;·&nbsp; [Quick start](#quick-start) &nbsp;·&nbsp; [Features](#what-it-does) &nbsp;·&nbsp; [Providers](#providers) &nbsp;·&nbsp; [Benchmarks](benchmarks/proof/README.md) &nbsp;·&nbsp; [Migration](docs/migration.md) &nbsp;·&nbsp; [FAQ](docs/faq.md)

</div>

Serane is a coding agent for your terminal, written in C++20. Use an API key, your ChatGPT plan or a local model, or have it
drive Claude Code, Codex and other agents over ACP. It is free and open source under the
[Apache License, Version 2.0](LICENSE): you pay your provider for model use, not Serane.

| Measured on the 1.0.0 build of 2026-12-25 | Serane |
|---|---|
| Download, Linux x86-64 release (static, .tar.zst) | **2.34 MB** |
| Binary on disk, the same release build, stripped | **5.72 MB** |
| Fixed token prefix | **~1,893 tokens** core, **~1,460** with `--tools exec` |
| Repeat file search | **0.78 ms** |

<sub>These were measured before the features added since, and have not been re-measured. Release sizes are for the static, text-only Linux x86-64 build (libcurl and mbedTLS built in, runs on any distribution), built with Zig 0.17.1 as the release workflow does. The download is the whole release archive packed with `zstd -19` (2.76 MB as .tar.gz). A source build linked against system libraries is smaller: see [Numbers](#numbers-release-build). The token prefix is the system prompt plus default tool definitions, captured through a mock provider endpoint and estimated at four characters per token. Repeat search is the median files-mode search in this repository (about 510 files) with the workspace snapshot cached. Token and search figures come from the same release build and the [proof package](benchmarks/proof/README.md) scripts.</sub>

> **No release is published yet.** [Build from source](#quick-start). The Homebrew and install-script commands, `/update`,
> `serane ssh` and the first-use browser-control download all fetch from a GitHub release, so they won't work until one is
> out.

## What it does

**Works in your codebase**

- Reads, searches, edits, patches many files at once and runs commands, with syntax checks after edits.
- Chains steps in one request with `exec`, and runs long commands as processes it can check, type into or stop.
- Follows `AGENTS.md`, including nested ones as it reaches their folders, and loads [Agent Skills](#skills) on demand.
- Gives commands your login shell's environment, so it finds the tools you do.

**Keeps you in control**

- [Approval modes](#approvals) choose what runs unasked. "Don't ask again" is kept per folder, and `/permissions` takes it
  back.
- [Undo and restore](#undo) put project files back, including changes a command made. Undo never writes to your git
  repository.
- Private key material is [removed from model requests](#safety).
- A project's MCP servers are [trusted by their definitions](#mcp-servers): change one and Serane shows you and asks again.

**Doesn't lose your work**

- Conversations are saved as they happen. Resume, fork, rename, attach or [hand off](#saved-conversations) to another model.
- What you typed and hadn't sent comes back after a crash.
- `serane usage` shows tokens and cost per day and model.

**Fits where you work**

- Use an API key, your ChatGPT plan or a local model, or drive Claude Code, Codex and other agents over ACP.
- [`serane ask --json`](#scripts) gives scripts one JSON object with the reply, tool calls, tokens and cost.
- [`serane ssh`](#servers-over-ssh) works on a server for one session while your keys stay on your computer.
- [MCP servers](#mcp-servers), [plugins](#plugins), [team mode](#team-mode), web search, browser and computer use.
- Runs as an ACP agent in editors, and has a [Node.js SDK](sdk/README.md).

## Quick start

Build from source (see [Build](#build) for prerequisites and putting it on your `PATH`):

```sh
git clone https://github.com/davaughnl/Serane.git serane
cd serane
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
./build/serane --help
```

Once a release is published, you will also be able to install with Homebrew or the install script:

```sh
brew install davaughnl/tap/serane
# or
curl -fsSL https://raw.githubusercontent.com/davaughnl/Serane/master/install.sh | sh
```

The script installs to `~/.local/share/serane` and `~/.local/bin`, without sudo, and verifies the download's SHA-256
checksum. The Linux builds are static, so they run on any distribution.

Serane runs on macOS 13 or later and on Linux. There is no native Windows build; on Windows, run the Linux version inside
WSL2.

`serane doctor` checks the install, providers, config and terminal at any time. It is offline and read-only; `--json` is for
scripts, and `--online` also checks for a new version.

Start a session and connect a provider in it, by signing in with ChatGPT or pasting an API key:

```sh
serane
```

Or pick a provider with `-s` (for example `serane -s anthropic`, `serane -s xai`, or `serane -s chatgpt` after
`serane login`), and add a prompt for a one-shot task. See [Providers](#providers).

## Explore

```sh
serane                          # interactive session
serane "add tests for the parser" # one-shot task
serane ask --json "why did the build fail?"  # one-shot task with a JSON result
serane -c                       # continue the last conversation in this folder
serane usage                    # tokens and cost per day and model
serane -a claude                # drive Claude Code over ACP
serane agents                   # list available ACP agents
serane mcp                      # list tools from configured MCP servers
serane acp                      # run Serane as an ACP agent
serane undo                     # undo the last turn's project file changes
```

[Provider configuration](docs/providers.md) · [Node.js SDK](sdk/README.md) · [Automation](docs/automation.md) ·
[Subagents](docs/subagents.md) · [Serane in Zed over ACP](docs/acp-zed.md) · [Spec and roadmap](SPEC.md)

[Migrating from Claude Code or Codex](docs/migration.md) maps commands, flags, config and concepts to Serane (provider
selection is `-s`, not `-p`). The [FAQ](docs/faq.md) covers PATH, provider keys, undo disk space, MCP trust, updates and
Windows/WSL2.

---

## Reference

### Providers

There are two ways to use a model.

**Serane is the agent** (`-s` or `SERANE_PROVIDER`), with its tools, feedback, approvals and compaction:

| `-s` | Sign-in | Default model |
|---|---|---|
| `anthropic` | `ANTHROPIC_API_KEY` | `claude-opus-5-5` |
| `chatgpt` (or `codex`) | `serane login`, with your ChatGPT plan | `gpt-6.2-sol` |
| `openai` | `OPENAI_API_KEY` | `gpt-6.2-sol` |
| `vercel` | `AI_GATEWAY_API_KEY` | `openai/gpt-6.2-sol` |
| `xai` (or `grok`) | `XAI_API_KEY` | `grok-4.7` |
| `opencode`, `opencode-go` | `OPENCODE_API_KEY` | `gpt-6.2-sol`, `grok-4.7` |
| `deepseek` | `DEEPSEEK_API_KEY` | `deepseek-flash` |
| `groq` | `GROQ_API_KEY` | `openai/gpt-oss-120b` |
| `cerebras` | `CEREBRAS_API_KEY` | `inkling-2-small` |
| `lyber` | `LYBER_API_KEY` | `deepseek-v4.1-flash-1214-abliterated` |

`ANTHROPIC_AUTH_TOKEN` works instead of `ANTHROPIC_API_KEY`, for an OAuth token. Without `-s`, Serane uses the provider you
last chose with `/model`, else Anthropic if it has a key, else the only other one you have set up. With several, it asks
rather than guess who gets your code. `serane models -s <provider>` lists models, and `-m` picks one.

In an interactive session:

- `/login` connects a provider: it opens your browser for ChatGPT, or takes an API key and checks it. Connect as many as you
  like. Keys are kept in `~/.serane/keys.json`, readable only by you, and a variable such as `OPENAI_API_KEY` wins over a
  saved one. `/logout` disconnects one.
- `/model` lists the models of every connected provider; type to search by model or provider. Choosing another provider's
  model mid-conversation carries on as [`/handoff`](#saved-conversations) does. `/model <id>` and `/model <provider>:<id>`
  work too.
- `/effort` opens the reasoning levels, which vary by model.

Choose with the arrow keys and Enter, or go back with Escape. `/history`, `/resume` and `/attach` also offer conversation
selectors. The next request uses the new settings. Some OpenCode models use another API, which OpenCode says it translates,
and its free models only work in OpenCode itself. `<PREFIX>_BASE_URL` (such as `OPENAI_BASE_URL`) changes an address, for
servers with a Responses API. Use `-e default` for models without reasoning settings.

Add compatible services and local servers in `~/.serane/models.json`, or the file named by `SERANE_MODELS_FILE`. A definition
selects Anthropic Messages, OpenAI Responses or OpenAI Chat Completions independently of the service, and can declare
authentication variables, model limits and compatibility options without rebuilding serane. See
[configuring providers](docs/providers.md) and the [example configuration](examples/models.json). Serane uses `~/.serane` and
`SERANE_` variables; data and settings under any former name aren't loaded automatically.

**Another agent does the work** (`-a`), with its own tools and sign-in, so no API key is needed: `serane -a grok`,
`serane -a opencode`, `serane -a codex` or `serane -a claude`.

`serane login` uses OpenAI's "Sign in with ChatGPT" for locally run apps, a preview that may not be open to every account.
Requests count towards your plan's limits. serane never reads Codex's own sign-in. The session is in
`~/.serane/chatgpt.json`, readable only by you; `serane logout` revokes and deletes it.

### Editing files

`edit_file` replaces one exact string. If several match, it reports the count and line numbers (unless the model passes
`replace_all`, which replaces every match). If none match, it can suggest a nearby line and show the first difference;
suggestions never change files. `write_file` writes one whole file.

`apply_patch` changes many files in one call, in the patch format of OpenAI's Codex (`*** Begin Patch`, then `*** Add File:`,
`*** Update File:` with an optional `*** Move to:`, or `*** Delete File:` sections, then `*** End Patch`). Lines are found as
Codex finds them: exactly, then ignoring trailing or surrounding whitespace, then treating typographic quotes and dashes as
ASCII. Unchanged lines stay as the file has them. Every file's new content is worked out before anything is written, so a
patch that doesn't apply changes nothing. Adding over an existing file needs it read first, as for `write_file`.

The model can group independent calls when useful, and check results before decisions that depend on them. Responses Lite
takes one top-level tool call at a time, though one `exec` call can still run several steps. serane skips reasoning summaries
on the Responses API while keeping the selected effort and encrypted reasoning history.

### Chaining steps with exec

`exec` runs a short JavaScript script, so dependent steps such as patching, building and testing share one model round trip.
Independent reads and searches can overlap with `await Promise.all([tools.read_file("main.cpp"), tools.search("parse")])`,
and a write waits for earlier reads.

Scripts call `tools.<name>(input)`, which returns `{output, ok}` (commands also give `exit_code`, or `process` if still
running). `bash`, `read_file`, `apply_patch` and `search` also take a plain string, and `exec_command` is another name for
`bash`. `text(...)` sets what the call returns, followed by a list of the calls made. `store(key, value)` and `load(key)`
keep JSON values between scripts, and `exit()` ends one early.

The engine is [QuickJS](https://github.com/quickjs-ng/quickjs), fetched at a pinned release when serane is built
(`-DSERANE_EXEC=OFF` leaves it out). It has no file system, network or processes, so a script reaches the machine only
through tools. Each call is approved, snapshotted for undo, checked and shown like one the model made itself; if you decline
one, the script stops. JavaScript may run for 30 seconds, not counting time in tools.

With `--tools exec` (or `SERANE_TOOLS=exec`), the only built-in tools sent with every request are `exec`, `apply_patch` and
the `tools` loader (browser/computer, MCP, wake and team `task` tools still are, when enabled). `search`, `read_file`, `bash`
and the on-demand tools run as `exec` host calls, with compact signatures in the `exec` description and full definitions from
the loader's `describe`. This shrinks the fixed prefix further, at the cost of more JavaScript per step. The default,
`--tools core`, keeps the core tools native. Resumed conversations keep the tools they were saved with.

### Feedback on tool results

serane tells the model what happened: edits, commands and mutating MCP calls report changed workspace files, and changed
files get parse-only checks (C/C++ with flags from `compile_commands.json`, Python, JSON, shell, JS, Go, Ruby, PHP). Process
polling and completion notices catch delayed writes too.

Each direct edit checks just the files it changed, and scripts can read `result.diagnostics` when present; diagnostics reach
the model even when a script doesn't print them. Edits and commands share a limit of four checks and ten seconds per model
response, and remaining files are reported as awaiting checks. Only failures, and the check that clears one, reach the model.
Passes, skips (missing checkers, unsupported types) and timeouts are recorded in the feedback state and usage log but cost no
tokens. Sensitive and outside-workspace paths, and files in folders of installed packages and caches (`node_modules`,
`.venv`, `__pycache__`, `vendor`, `.git` and the like), aren't checked automatically.

Compiler, CMake and CTest output produces a separate verification note, including changes from the previous identical
command. Notes share a 6 KB batch budget. A bounded ledger keeps the latest 32 checks across compaction and resume, marking
resumed evidence stale. Changes invalidate related evidence, and a skipped check doesn't clear an earlier failure. Syntax
success covers only parsing.

File identity includes change time and inode, and replacing a file compares a SHA-256 fingerprint of the bytes the model read
immediately before writing. Unsafe compiler flags and git settings aren't used. `--no-feedback` turns off checks and notes
but keeps overwrite protection. See [SPEC.md](SPEC.md).

### Approvals

serane asks before doing something it can't take back, as a short list: **↑↓** and **Enter**, a number at once, or **y**,
**a** or **n** then **Enter**. "Don't ask again" always needs **Enter** (`a` or `2`), so typing an instruction can't save a rule. Typing
anything else answers "No" and tells the model what to do instead.

The approval mode sets what runs without asking: `--approvals <mode>`, `$SERANE_APPROVALS`, or `/approvals` to switch.

| Mode | Runs without asking |
|------|---------------------|
| `auto` (default) | reading this folder and outside it (except secrets, hidden files in your home folder and `~/Library`), read-only commands in it, and changes that `/undo` puts back: edits to ordinary files here; `rm`, `mv`, `cp`, `chmod`, `sed -i` and `tee` on them; output redirected to them or to `/tmp`; local git commands (`add`, `commit`, `checkout`, `stash`, `reset`, ...); builds, tests and the folder's own scripts (`make`, `cmake --build`, `ctest`, `cargo test`, `npm test`, `pytest`, `./build/x`, ...), with `cd` into subfolders and plain `NAME=value` variables. Every path must stay in the folder |
| `ask` | reading this folder, and read-only commands in it |
| `read` | also reading outside it, except secrets, hidden files in your home folder and `~/Library` |
| `sudo` (`-y`) | everything |

In every mode, secrets (`.env`, keys, `.ssh`, ...), hidden files such as `.git/hooks`, anything outside the folder, installs,
network commands (`git push` included), `bash -c`/`python -c` code and substitution (`$VAR`, `$(...)`) still ask. "Don't ask again"
is kept for this folder; `/permissions` lists what you allowed and takes it back. A fixed list of dangerous commands (`sudo`, `curl ... | sh`, `rm -rf ~`, `git push --force`,
writing to shell startup files, ...) says why it asks, and is asked every time, even after "always". Undo saves ignored files
only up to 5 MB each, so deleting a larger generated file can't be undone.

### Long-running and interactive commands

A command still running when `bash` stops waiting (2 minutes by default) isn't killed: it becomes a numbered process that the
model can check, wait for, type into or stop with the `process` tool. With `tty`, a command runs in a real terminal, for
REPLs, debuggers and prompts. Starting one, and everything typed into it, needs approval, shown with the process and the last
line it printed. Full-screen programs aren't supported.

Long output is saved to a file the model can search. `/ps` lists processes and `/stop <id>` stops one. When an interactive
serane exits, or on `/clear`, processes stop and their logs are deleted. After `serane "prompt"` they are left running, so a
task can leave a server up, and serane prints how to stop each one and where its output goes. Ctrl-C stops them all, and
those with a terminal always stop.

### Undo

serane saves your project's files before and after anything that may change them, including commands and MCP tools, and
before each prompt, so your own changes are saved too. It needs git, but not a git repository.

```
serane undo                 # undo the file changes of the last turn; repeat to go further back
serane redo                 # take that back
serane restore              # list every saved state, with what came before it
serane restore <id>         # put all files back as they were then. It asks first, unless you add -y
```

`/undo`, `/redo` and `/restore` do the same in a conversation, also with `serane -a`, where files are saved only before and
after each turn. The model is told with your next message; the conversation itself doesn't change (see `/fork`).

- **Undoing never loses anything that was saved.** It saves the current files first, so it can be undone too.
- Undo changes only the files that turn changed. A file that changed again since is left alone, and listed.
- Your own repository is never written: not its index, commits, branches or hooks. If git commands moved or deleted branches,
  tags or the latest stash, serane says where they were, but leaves them as they are.
- If the project's root changed since the last turn from this folder, for example because its `.git` was deleted, these
  commands use that turn's saves, and say so. After another turn that changes files, go to the old root to use them.
- Files are saved and put back exactly, with their permissions. The project's git attributes and filters aren't used.

**It can't undo everything:**

- Anything outside the project: a `git push`, a database, a deployment or files elsewhere on your computer.
- Ignored folders (such as `node_modules` and `build`), files over 50 MB, ignored files over 5 MB, unreadable files, empty
  folders and `.git` itself. Without git, common dependency folders are left out too. `serane restore` lists what the last
  save left out.
- States between two saves, such as a file a command creates and then deletes. With `serane -a`, that is a whole turn.
- Nothing is saved for your home folder or one containing it, or for projects over 100,000 files or 2 GB. If files can't be
  saved, serane warns you and carries on.

Saves are in `~/.serane/undo`, which only you can use. **This includes ignored files such as `.env`**, so they hold another
copy of any secrets in them, unencrypted. You can delete the folder while serane isn't running, or use `--no-undo` to save
nothing.

**Saves are limited, so they can't keep growing.** Your project folder doesn't grow at all. serane packs its saves, so small
changes take little space, and drops the oldest at a limit:

| | Default | To change it |
|---|---|---|
| Age | 30 days | `SERANE_UNDO_DAYS=7` |
| All projects together | 5 GB | `SERANE_UNDO_GB=2` |
| Each project | a fifth of that, 1 GB | |

- **Dropped saves are gone for good**: they can't be undone or restored, but your current files aren't affected.
- Turns are dropped whole, and the last 5 always stay, with the save before them. If those alone are over a limit, it is
  exceeded until they can be dropped. Saves made outside turns count towards the 5.
- A project's saves are deleted after 30 days unused. If all projects are over their limit, the least recently used go first,
  but never any used in the last day, or the current project's.
- This happens in the background and makes way for new saves. A project that reaches twice its limit has to finish first, so
  serane may pause. Until then, and briefly while packing, sizes can be above a limit.
- With less than 1 GB of disk space left, serane warns you and stops saving by itself. Undo still works if there is room to
  save the current files.

`serane restore` shows how much space they use.

### Updates

An interactive session prints a line when a newer release is out, and `/update` installs it. An installed copy is updated
from the release's archive, checked against its SHA-256 sum, and a Homebrew one with `brew upgrade`; the new version is used
from the next start. A plain copy on your `PATH`, such as one from `cmake --install`, is replaced by a link to the release. A
serane run from a build folder isn't touched, and doesn't check.

To check, serane asks GitHub for the latest release's version, at most once every 6 hours. `SERANE_UPDATE_CHECK=off` turns
that off.

### The text interface

`serane` runs in any terminal as a text interface: the conversation with collapsible tool calls and diffs, approvals and a
context meter. One-shot prompts (`serane "..."`) print text too.

| Keys | |
|---|---|
| Enter; Shift-Enter or Ctrl-J | send; new line |
| `/` | commands, with a menu: ↑ ↓ choose, Tab completes |
| ↑ ↓; Page Up, Page Down | earlier prompts; scroll |
| Ctrl-O | show or hide a tool call's output |
| Enter while it works; ↑ | queue a message for the model; take queued ones back |
| Esc or Ctrl-C; Ctrl-D | stop; quit |

While it works, it shows the end of its thinking, the file being written and how far it has got, and the last lines a running
command printed. Each turn ends with its time, requests, tokens and, for models with a known price, its cost (not with a
ChatGPT plan, where requests aren't paid for one by one). `--no-thinking` hides the thinking and stops asking OpenAI for
summaries of it. OpenAI may refuse those to an organization it hasn't verified; serane then says so and carries on without
them.

When a turn ends or needs your approval while you're in another window, serane sends a desktop notification, in terminals
that show them, or rings the bell. `SERANE_NOTIFY=bell` always rings it, and `SERANE_NOTIFY=off` does neither. In terminals
that don't say which window you're in, it notifies after 10 seconds without you.

Approvals are answered in the prompt: `y`, `a` (always) or `n`, then Enter, or type what to do instead. Keys pressed in the
half second after a question appears don't answer it. `/restore <id>` doesn't ask again, as typing the id confirms it.
`/resume` lists conversations, and `/resume <number>` continues one.

### In Rex

In [Rex](https://www.superlogical.com/rex), serane tells the terminal what it is doing, so tabs and the session picker show
when it works, needs your approval, has finished or has failed, team-mode child agents included. This uses the
[Program Status Protocol](https://www.superlogical.com/rex/docs/build/program-status) (OSC 7501); `SERANE_STATUS=on` sends it
to any terminal, and `off` sends nothing.

It also tells Rex how to continue the open conversation (OSC 7577), so Rex can bring it back after a restart or crash, but
not after you quit. Rex only does that for programs you trust: add the rule in [docs/rex.md](docs/rex.md) to your Rex
configuration. A conversation started with `--sudo` comes back in `auto` mode. Neither works inside tmux or screen.

The [Rex plugin](plugins/rex/README.md) adds split panes: `/pane` shows a process's output as it grows, and `/diff` what
changed.

### Messages while serane works

While serane works, there is a message box at the bottom of the terminal, also with `serane -a`:

- **Enter** queues a message. The model gets it after its current tool calls, or as the next prompt if it has finished.
- **Ctrl-S** (or Ctrl-Enter, in terminals that tell it apart) sends what is queued, and what you have typed, now. A reply is
  interrupted, and the model is told what you had seen of it. A command keeps running in the background. Tool calls that
  haven't started are skipped. An MCP call or file change finishes first.
- **Up** takes queued messages back to edit them. End a line with `\` to continue it; pasted lines stay together.
- **Ctrl-C** stops and sends nothing. What you had queued goes back in the box, as it does after an error.

Commands such as `/compact` wait until the turn ends. The box closes while serane asks for approval, so nothing typed in it
can be an answer. With `serane -a`, messages always wait for the turn to end, because agents can't take one during it; Ctrl-S
cancels the turn, so what happens to a running command is up to the agent. Windows smaller than 30x8 and `TERM=dumb` have no
box, and what you type there waits until serane has finished.

What you have typed and not sent, at the prompt or in the box (queued messages too), survives a crash, a kill or closing the
terminal: the next serane in the same folder puts it back in the input, and sends nothing until you do. It is kept in
`~/.serane/drafts`, readable only by you, with private keys removed. `--no-save`, `TERM=dumb`, windows smaller than 30x8 and
input that isn't a terminal keep no draft. Two serane sessions in one folder share it.

### Saved conversations

```
serane -c "now add tests"   # continue the last conversation in this folder (or just: serane -c)
serane -r                   # choose one from this folder; v1, v2, ... show one first
serane --session <id>       # continue this one

serane sessions             # list this folder's conversations (--all for every folder)
serane sessions <id>        # show one, with its turns numbered; <id>:2-5 shows only those turns
serane rename <id> <title>  # give one another title
serane usage                # tokens and cost per day and model

serane --session <id> --fork --at 3             # continue a copy of its first 3 turns (also with -c and -r)
serane --attach <id>:2-5 "do the same here"     # give the model part of a past conversation (can be repeated)
```

In an interactive session, `<chat>` is an id or a number from the last `/history`:

| | |
|---|---|
| `/history [all]` | list this folder's conversations, or every folder's |
| `/show [<chat>]` | show this conversation or another one |
| `/resume [<chat>]` | switch to another conversation from this folder |
| `/fork [<n>]` | switch to a copy of this conversation, or of its first `n` turns |
| `/rename <title>` | give this conversation another title, shown by `-r` and `/history`. A copy keeps its own |
| `/handoff [<provider>[:<model>]] [<message>]` | carry on with another provider or model. Alone, it offers the providers that are set up |
| `/attach <chat>` | attach a past conversation to your next message. `/attach` lists them, `/detach` removes them |

Conversations are saved as they happen, so they survive a crash. They keep their provider, model, effort, system prompt and
tools; only model and effort can be changed, with `-m` and `-e`. If serane was killed while a tool ran, the model is told
that the outcome is unknown, and serane never runs the call again by itself. One-off approvals aren't kept, files must be read again
before they are replaced, and processes don't carry over. Switching with `/resume`, `/fork` or `/handoff` stops them.

**Showing** one includes every turn, even compacted ones, but not refused or rejected ones.

**Handing off** moves the work to another provider or model, such as at a usage limit: `/handoff openai finish the tests`, or
`/handoff openai:gpt-6.2-astra`. The new model starts its own conversation with an account of this one, made from the saved
log without asking any model: your messages, the replies, the tool calls and the end of each command's output. It takes up to
60 KB (about 15K tokens), or a quarter of a smaller context window. If that isn't enough, it keeps the first turn and the
latest ones, names the files changed in the rest and says which turns were left out. Reasoning, images and file contents
aren't included. All of this goes to the new provider with your next message. The original is unchanged, and handing off
again brings the turns from every conversation in the chain. To change only the model at the same provider, `/model` keeps
the whole history.

**Forking** never changes the original. The copy has exactly what the model had at that point, even if it was compacted
later. Files aren't changed back, and the model is told that.

**Attaching** works for conversations from any folder or provider, and serane warns you if one will be sent to a different
provider. The model gets prompts, replies and the names of tool calls, as background and not as instructions, but no tool
output. Each can be up to about 60 KB, and 120 KB in all. A long one keeps its first turn and its latest ones, and serane
says which are left out. Attachments are saved as part of the new conversation.

Conversations are in `~/.serane/sessions`, readable only by you. They aren't encrypted and can hold anything the model saw,
including secrets. serane never deletes them, but you can; `--no-save` keeps a conversation from being saved. Conversations
with `serane acp` and `serane -a` aren't saved.

### Project instructions

Declare project build, test and lint commands once in the repository's `AGENTS.md`. serane reads `~/.serane/AGENTS.md`, then
`AGENTS.md` (or `CLAUDE.md` in a folder without one) from the repository root down to the current folder. Deeper ones load
when the model first reads or edits a file there, a search has hits in it, or a command names a file in it. Files that lead
outside the project or to secrets are skipped. `--no-instructions` turns this off.

### Skills

A skill is a folder with a `SKILL.md`: a `name` and `description` header, then instructions. serane loads them from
`~/.serane/skills`, `~/.agents/skills`, and the project's `.serane/skills` and `.agents/skills`; the project's only once you
trust the folder's skills. The model is told names and descriptions, and reads a skill when a task needs it. Of two with one
name, yours counts. `/skills` lists them.

### Login shell environment

Commands get what your login shell's environment has and serane's doesn't, such as `PATH` entries. It is read at the first
command, again after a shell startup file changes, and kept in memory only. Variables serane was started with win, and
providers' keys are withheld as before.

### Safety

**Approvals**

- Commands that only read run without asking, also when joined with `|`, `;`, `&&`, `||` or newlines, as long as every part
  only reads. Output can be sent to `/dev/null`, but not to a file. `sed` runs only to choose lines (`sed -n '10,20p'`). `cd`
  runs only with the full path of this folder. Anything serane doesn't recognize asks.
- Approvals show the whole command, diff or MCP input, with control characters made visible.
- "Always" (`a`) holds in later sessions of the same folder, saved in `~/.serane/permissions.json`, never in the project.
  `/permissions` lists the rules and `/permissions remove <number>|all` drops them. For commands, it remembers the exact command (any arguments only for `git add` and
  `git commit`). For `write_file`, `edit_file` or `apply_patch`, it covers that tool on ordinary files in this folder (for a
  patch, every file it names must be one). Files outside it (after following links), hidden files and folders (such as `.git`
  and `.mcp.json`), files that usually hold secrets and hard-linked files still ask each time. So does every write if serane
  runs in your home folder or one that contains it. For other tools, such as MCP tools, it covers all calls to that tool,
  except in the gx app (next).
- In the gx app, reading pages, the console and network requests, screenshots and listing terminals don't ask. One "always"
  covers opening pages, clicking and typing in its browser. Running JavaScript, reading a terminal and each computer-use tool
  have their own. For anything that runs commands it covers only that exact call, and typing into a terminal always asks.
- Reading outside the workspace, or files like `.env`, private keys and saved conversations, asks first. Downloaded source in
  `~/.cargo/registry/src`, `~/.rustup/toolchains` and `~/go/pkg/mod` doesn't, except for such files. Commands aren't
  sandboxed: a recursive search can still show a secret file it wasn't given by name.
- Commands, MCP servers and syntax checks don't get the providers' API keys (`ANTHROPIC_API_KEY`, `ANTHROPIC_AUTH_TOKEN`,
  `OPENAI_API_KEY`, `AI_GATEWAY_API_KEY`, `XAI_API_KEY`, `OPENCODE_API_KEY`, `DEEPSEEK_API_KEY`, `GROQ_API_KEY`,
  `CEREBRAS_API_KEY`, `LYBER_API_KEY`, `EXA_API_KEY` and credential variables named by custom providers). To pass some on,
  for tests that need one, name them before starting serane: `SERANE_PASS_KEYS=OPENAI_API_KEY,XAI_API_KEY`. To give one to a
  single MCP server, set it in that server's `env`. Agents run with `serane -a` still get them all. This prevents accidental
  leaks, but doesn't stop a command that looks for keys: it can read files, such as the keys saved with `/login`, and the
  environment serane started with (`ps eww` on macOS). Other variables, such as `GITHUB_TOKEN`, are passed on.

**Private keys**

- Every model request, file read and search has private key material removed: PEM and OpenSSH key blocks, and lines printed
  with a key file's name. A key that was re-encoded or cut apart, key lines printed with neither, PuTTY `.ppk` files and
  what an agent run with `-a` reads itself are not caught. Your screen and saved conversations still show what a command
  printed.

**Writes**

- `write_file` won't replace a file unless the model has read all of its current content, even with `--no-feedback`. After
  compaction it has to read it again.
- Writes replace the file in one step where possible. If one fails (a full disk, for example), serane says so and keeps the
  old content.
- serane marks its own notes and instruction files with a random code for each session, so a file or command output can't
  pass itself off as them.

**Tokens and caching**

- With any provider, each turn ends with its request count and how much of its input came from the prompt cache. serane warns
  when a request misses a cache it should have hit, and before a model or effort change makes the next one miss.
- `~/.serane/usage.jsonl` records token counts (`reasoning` is the part of `output` spent thinking, where the API reports
  it), request bytes, elapsed milliseconds, and cache and preview settings. Reply records include `first_delta_ms`,
  `first_text_ms` and `first_tool_ms` when observed, measured from the start of that HTTP attempt to the first corresponding
  callback. `tool_ms` is cumulative execution time including waits, excluding approvals. `parallel_reads` counts reads
  dispatched to workers. `cost_usd` is the request's cost at list prices, for models priced in `src/catalog.cpp` (left out
  for others). `SERANE_USAGE_LOG` names another file, or `off`. ACP clients get the token counts with each prompt's response.
- `/usage` shows this session's tokens and cost, and `serane usage` the totals per day and model from that log. A price that
  isn't known is said to be unknown, and requests on a ChatGPT plan aren't priced.
- Prompt caching follows a catalog of providers and models (`src/catalog.cpp`), since each asks for it differently: Claude
  gets `cache_control`, OpenAI and xAI a cache key, OpenAI's GPT-5.6 and later `prompt_cache_options`, Claude through the
  Vercel gateway `caching: "auto"` with `x-session-affinity`, and OpenCode its session header. `SERANE_CACHE_RETENTION` sets
  how long entries last: `short` (each provider's default), `long` (Claude 1 hour, OpenAI 12 or 24 hours, at a higher write
  price; dropped with a note if a model refuses it) or `none`.
- Changing effort (`-e` when continuing a conversation, or from an ACP client) doesn't restart the cache on models that take
  it in the conversation: Claude Opus 5.5, Sonnet 5.5, Haiku 5.5, Opus 5, Fable and Mythos 5.1/5.2 (per-message effort), and
  OpenAI's GPT-6 models with an API key (`configuration_update`). Others warn once.
- While serane waits for you, it refreshes Claude's prompt cache shortly before the entry expires by sending the last request
  again with no output, for up to 30 minutes, as long as that saves more on average than it costs (it assumes a 15% chance
  you're back before expiry and needs a saving of at least $0.05, so it only runs for long conversations). Refreshes are
  counted in the usage totals and logged as `"kind": "warm"`. `SERANE_CACHE_WARMING=off` turns it off.

**Keeping context small**

- Older tool results fold (after caveman's aged-output compaction): before a request, results older than the last four, of
  1,000 bytes or more, shrink to their first two lines, up to 16 lines that mention errors, warnings or test totals, and
  their last three, with the whole result saved to a file named in it until serane exits. A `read_file` result folds to its
  path and available line range. Dense single-line outputs may shrink to a log path alone. Folding can start at 80% of the
  automatic compaction threshold when it saves at least 2,500 tokens. It also happens when the prompt cache has expired (or
  there is none) and that saves 2,500 tokens per request, or, with the cache warm, when the tokens saved over the next
  requests clearly outweigh rewriting the cache from the first folded result (12+ results, 10,000+ tokens, at most every 18
  requests). Folded results never change again, so they stay cached. `SERANE_FOLD_RESULTS=off` turns it off.
- Automatic compaction starts at 50% of the model's context window, or at 150,000 tokens if the window isn't known.
  `--compact-at` or `SERANE_COMPACT_AT` changes it: a share such as `70%`, or a number of tokens such as `300000` (kept under
  95% of a known window). The window comes from `SERANE_CONTEXT_WINDOW`, else `models.json` or the catalog, else a "too long"
  error that states it, so serane compacts before reaching it again.
- `read_file` shows 600 lines (or 40,000 characters) unless asked for more. Command output loses color codes and progress
  redraws, runs of identical lines become one line and a count, and output over 10,000 characters keeps its start, its end
  and the lines between that mention errors or warnings, with the rest in a log file. Lines the model already read from an
  unchanged file aren't shown again (asking twice in a row shows them).
- Compact previews keep the start and end of large recognized build logs, error and warning lines from the middle within a
  size limit, and omission counts. Verification notes are separate. Previews also cover large MCP text results holding
  uniform JSON rows. The result points to the retained output for exact reads or searches while serane runs, and a bash call
  can set `preview: false` for the usual output window. `SERANE_TOOL_PREVIEWS=off` disables previews.
- Model requests keep up to two distinct recent tool images within 10 million base64 characters combined. Duplicate and older
  images become text markers, and saved session results keep the originals. Text-only Chat Completions models get a text
  marker for every tool image.

**Search and reads**

- The `search` tool finds literal text, files or likely declarations in the workspace. Mode `regex` uses ripgrep (`rg` on
  PATH) with the same workspace limits. For example, `{"mode":"symbols","query":"StreamAccumulator","glob":"src/*.cpp"}`
  returns matching lines grouped by path. Hits give a line number, a snippet and, when recognized, the enclosing function's
  line and signature. Signature hints are lexical and never filter results. Pass `next_offset` as `offset` for the next page.
  Search uses the workspace file list and skips symlinks and sensitive paths. Content search skips files over 4 MiB and
  reports a partial result after 128 MiB of scanning.
- `read_file` with `outline: true` gives a short declaration list, and with `symbol` a unique declaration and up to 150 lines
  by default. Detection is lexical and can miss multiline declarations or include extra lines; use `offset` and `limit` for
  precise ranges. An outline never counts as a full read for overwrites.
- `read_file` also shows images (PNG, JPEG, GIF, WebP) and videos, so the model needs no browser to look at one. Images over
  1568 px on the long side are scaled down with ffmpeg, or `sips` on macOS. A video comes back as one contact sheet of 8
  evenly spaced frames with their times; `start` and `end` (seconds) pick a part, and `frames` sets how many (1-16; 1 gives
  one full-size frame). Videos need `ffmpeg` and `ffprobe`. Inside `exec`, images that calls return are shown to the model
  with the script's result.
- Up to four consecutive reads and searches can run together, including inside `exec`. Calls needing approval run separately.
  Feedback, history and tool results keep their original order.

### Scripts

`serane "prompt"` exits 0 only if the turn finished, 130 if interrupted and 1 otherwise (API error, refusal, denied tool
call, a limit or a reply that was cut off). `--max-turns <n>` stops after n model requests.

`serane ask "prompt"` does the same, and reads the prompt from stdin when there is none on the command line
(`git diff | serane ask`). With `--json`, stdout gets exactly one JSON object and everything else goes to stderr:

```sh
serane ask --json "summarize the current changes" | jq -r .final_output
```

| Field | What it holds |
| --- | --- |
| `final_output` | the model's last reply, after its last tool call |
| `session_id` | the saved conversation, for `--session` (`null` with `--no-save`) |
| `tool_calls` | `name`, `input`, `is_error`, `duration_ms` and `preview` (the first 500 bytes of the result) of each call |
| `denied_approvals` | `name` and `input` of each call that was not approved |
| `usage` | `input_tokens`, `output_tokens`, `cache_read_tokens`, `cache_write_tokens` |
| `cost_usd` | at list prices; `null` if the price isn't known or a plan covers it |
| `stop_reason` | such as `end_turn`, `denied` or `cancelled`; `null` if no turn ran |
| `exit_code`, `error` | the exit status, and why it failed (`null` on success) |

A call that needs approval asks on stderr only when stdin and stderr are both terminals. Otherwise it is refused and
listed in `denied_approvals`; `--approvals` and `-y` say what may run unasked. A mistake in an option's spelling or value
is reported on stderr alone, with status 2. `--json` can't be used with `--agent`. After `-a <agent>`, `ask` is just the first word of
the prompt.

### Web search

The model can search the web with `web_search` and read public pages with `web_fetch`. Both use [Exa](https://exa.ai) and
work without an account up to Exa's limit for that. To go beyond it, add an Exa API key with `/login exa` or `EXA_API_KEY`.

- **What leaves your computer:** search queries, what the model wants from the results and the addresses it reads go to Exa,
  not your files. The model is told to keep secrets and private code out of them.
- **What asks first:** in `auto` mode searches run by themselves, and so does reading an address you wrote or that came up in
  earlier results. Any other address asks, as a page could try to have the model send something private in one. `ask` asks
  for every call.
- Local and private addresses, such as `localhost`, are refused.
- `--no-web` or `SERANE_WEB=off` turns both tools off. New conversations have them; ones saved before keep the tools they
  had.
- Child agents in team mode get them only if their role lists them in `tools`.

### Servers over SSH

```sh
serane ssh user@server "why is nginx down?"
```

This runs Serane on a Linux server (x86_64 or arm64) for one session. Nothing has to be installed there, and the server needs
no internet access. The host is whatever `ssh` takes, including names from `~/.ssh/config`.

1. Your own `ssh` makes one connection, so you sign in once.
2. A static Linux Serane is copied to a temporary folder there. The first time, it is downloaded from this version's release
   to `~/.serane/remote`, and its checksum is checked.
3. You work with it in your terminal. It edits, builds and tests without asking by default (`--approvals` or `-y` for
   something else). The session stays open after the first answer.
4. When you quit, the folder is deleted. If the connection drops, the server deletes it by itself.

**Your keys stay on your computer.** The Serane on the server sends its model requests back through the SSH connection, and
your computer adds the key and passes them on, only to the model provider you started with, its model list and web search.
What the model reads on the server still goes to that provider. Someone who controls the server can't read your key, but can
use the connection to make model requests while the session is open, so it passes on at most 500 (`--max-requests`).

- `--dir <folder>` chooses where to work, `-s`, `-m` and `-e` the model, and `-i`, `-J`, `-o` and `--port` go to `ssh`.
- Commands can't be given a password, so use a user that is root or may use `sudo -n`, or run the last step yourself.
- The conversation isn't kept, and `/undo` isn't available. Serane is told to copy a configuration file before editing it.
- It works where sshd forbids port and socket forwarding, as many managed servers do.
- Without a terminal, the prompt runs once, and anything that needs approval is refused.

### Browser and computer use

Start a new chat with `serane --browser` for isolated Chrome or `serane --computer-use` for macOS apps; both flags can be
combined. Each operation asks for approval except in `sudo` mode. Browser control needs Node.js 20+ and Chrome, and the first
use downloads Playwright (about 3 MB) from serane's release. [Setup, scope limits and examples](docs/automation.md) cover the
optional dependencies and privacy settings.

### MCP servers

`~/.serane/mcp.json` (user) and `./.mcp.json` (project, asks for trust; see below), in the usual format:

```json
{"mcpServers": {
  "github": {"command": "npx", "args": ["-y", "@modelcontextprotocol/server-github"],
             "env": {"GITHUB_TOKEN": "${GITHUB_TOKEN}"}},
  "docs":   {"type": "http", "url": "https://example.com/mcp",
             "headers": {"Authorization": "Bearer ${DOCS_TOKEN}"}}
}}
```

Serane speaks stdio and Streamable HTTP, and MCP 2026-07-28 (`server/discover`) with fallback to the 2025-11-25 `initialize`
handshake. Tools appear as `mcp__<server>__<tool>`, and those marked `readOnlyHint` skip approval.

The model doesn't get every tool's definition with every request. One small tool, `mcp`, finds, describes and calls the
others, alongside a list of your servers with as much about their tools as fits in about 8 KB: all the definitions if they
are small, and otherwise what each tool does, their names or how many there are. Search sends up to two matching definitions,
with short descriptions for more candidates. The `describe` action returns a named tool's full definition, including
definitions too large for a search result.

- Approvals, "always", undo and history are always about the real tool and its input, never about `mcp`.
- The model must have seen a tool's current definition before calling it, also after compaction or resuming, so a changed
  tool can't run as if it hadn't changed. If it hasn't, serane sends the definition instead of running the call.
- Slow servers delay the first reply by at most a second. Searching one, or using its tools, waits for it.
- A result with over 12,000 bytes of text in all is shortened. All its text, up to 16 MB, is saved to one private file that
  the model can search and that is deleted on exit. Only the latest 20 of these files are kept.
- A resumed conversation that started with any MCP server can use tools added or changed since. Conversations from before
  this keep the tools they started with.

Trust in a project's servers covers their definitions as `.mcp.json` has them (command, args, env, url, headers, cwd). If
one changes or is added, serane shows what changed and asks again, and rules you saved for that server's tools are dropped.
`/mcp` shows the trusted servers, and `/mcp revoke <name>|all` stops trusting them (running ones stay until you exit). A
script the command points to can change without asking. Folders trusted by an earlier version are asked once more.

The same servers are passed to ACP agents in `serane -a` mode.

### Plugins

A plugin is a folder with skills, slash commands, MCP servers and hooks, which can stop a tool call or a message. Its code
runs in its own processes, never inside serane.

```sh
serane plugin add https://github.com/you/my-plugin#v1   # or a folder; asks first
serane plugin list
serane plugin remove my-plugin
```

A project's own plugins, in `.serane/plugins`, need your approval, and need it again whenever they change. See
[docs/plugins.md](docs/plugins.md) to write one.

### Team mode

Off by default. With `--team` (or `SERANE_TEAM=on`, or `"enabled": true` in a `team.json`), the model becomes an orchestrator
that can split work into tasks and run them in parallel child agents, each in a role whose provider, model and tools you
choose. `--no-team` and `SERANE_TEAM=off` win over the files.

**`/team` sets it up** in an interactive session. Add a teammate from the list (reviewer, researcher, tester, frontend,
writer) or describe your own, then choose what it runs on: an installed agent, or any model of a connected provider. Choose a
teammate to change or remove it. Adding one turns team mode on. It applies from the next conversation and is saved in
`~/.serane/team.json`, which you can also edit.

There are two built-in roles. `orchestrator`, the main session, plans, delegates, reviews what the children did, runs builds
and tests and reports to you. `worker` implements one task, by default with the orchestrator's model. Add your own roles in
`~/.serane/team.json` (or `SERANE_TEAM_FILE`) and `./.serane/team.json` (project, asks for trust once per folder, like
`.mcp.json`). A project role replaces a user role of the same name as a whole.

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

A role can also run in another agent you have installed and signed in to, such as Claude Code, Codex, Grok or OpenCode, so
one team can mix subscriptions and API providers:

```json
{
  "enabled": true,
  "roles": {
    "worker":   {"agent": "claude", "model": "opus"},
    "fixer":    {"description": "Small, well-defined fixes.", "agent": "grok", "edits": true},
    "reviewer": {"description": "Reviews a finished change for bugs.", "agent": "codex"}
  }
}
```

`agent` is an id from `serane agents`; `serane team` lists the ones ready here. `edits` says whether the role may change
files (default: only `worker`). `model` and `effort` are the agent's own names for them. You can also just ask ("have grok
review this"): the model can pick an agent for one task.

The model IDs are examples. A role takes `description` (required for your own roles), `provider`, `model`, `effort`, `tools`
(from `search`, `read_file`, `write_file`, `edit_file`, `apply_patch`, `bash`, `exec`, `web_search`, `web_fetch`; default
`read_file`), `instructions` or `instructionsFile`, and `maxTurns` (default 40). The orchestrator takes only `provider`,
`model` and `effort`, and only when `-s` and `-m` aren't given. Every role's provider is checked at startup. `serane team`
and `/team` list the roles and their models; `/team on` and `/team off` apply from the next conversation (`/clear` starts
one).

- A task that may change files lists them (or folders). Tasks in one group can't share files, and a child can't write
  anything else, even with `-y`. Children's shell commands may only read: the orchestrator builds and tests afterwards.
- Children start with a fresh context: the task's brief, the group's contract and their role's instructions. They never get
  `task`, `process`, `wake` or MCP tools.
- Another agent works in a private copy of your git repository, with your uncommitted changes but without ignored files such
  as `.env` and `node_modules`, where it can build and test. Only changes to the task's files are brought back, under your
  approval mode, and never over a file that changed meanwhile. The copy is deleted afterwards. This keeps changes apart but
  isn't a sandbox: the agent runs with its own settings and decides what to ask about.
- Children's approvals are asked one at a time and name the task, role and model. Ctrl-C stops the whole group.
- `task` waits for the whole group, then returns each child's report (at most 6000 bytes each). `/undo` undoes everything the
  group changed, and the orchestrator gets the usual change notes.
- Children's tokens count towards the turn and `/usage`, and each line in `usage.jsonl` says which `role` made it.
- Not yet: background groups that let you keep talking while they run, and team mode in `serane acp`. See
  [the design](docs/subagents.md).

### ACP

- **Agent** (`serane acp`): add it to the gx desktop app with `~/.gx/agents.json`:
  `{"agents": {"serane": {"label": "serane CLI", "command": "~/.local/bin/serane", "args": ["acp"]}}}`. Apps that can open a
  terminal for it, such as that one, offer "Sign in with ChatGPT" if no provider is set up. In Zed, add an `agent_servers`
  entry with the same command. Modes are `auto`/`ask`/`read`/`sudo`, with model and effort as config options. At startup it
  loads your login shell's environment, so tools like `npm` are found even when the editor was started from the Dock; the
  editor's variables win. If the editor sets any provider's key or address, none are taken from the shell.
- **Client** (`serane -a <id>`): built-ins `claude`, `codex`, `gemini`, `fx`, `grok`, `opencode`, plus any agent in
  `~/.serane/agents.json` or `~/.gx/agents.json`. Handles sign-in, permission prompts, file reads and writes, plans, `/mode`
  and `/model`.

## Numbers (release build)

Linux x86-64, the 1.0.0 build of 2026-12-25, measured before the features added since:

| Build | Binary, stripped | Compressed |
|---|---|---|
| Release: static, text-only (libcurl and mbedTLS built in) | 5.72 MB | 2.34 MB .tar.zst, 2.76 MB .tar.gz (whole release archive) |
| From source: text-only, system libraries | 2.37 MB | not a download |

The last row doesn't count system libraries such as libcurl and libstdc++. Sizes vary with compiler and library versions.

On the release build, the fixed token prefix is **~1,893 tokens** in core mode and **~1,460** with `--tools exec`
(mock-endpoint capture, four characters per token; the working directory path is part of the prompt, so it moves by a few
tokens), and the median repeat files-mode search in this repository (about 510 files) is **0.78 ms**. Run the
[proof package](benchmarks/proof/README.md) with `--serane <binary>` to reproduce them; the recorded
[results](benchmarks/proof/RESULTS.md) are from this release build.

The macOS build links system libcurl, zlib and libc++. QuickJS is included by default and can be disabled at build time.

## What's inside

| File | What it does |
|---|---|
| `src/json.cpp` | JSON parser/serializer, ordered keys (prompt cache stays byte-stable), UTF-8 sanitizing |
| `src/http.cpp` | libcurl streaming POST on one reused handle: warm TLS with session resumption, HTTP/2 where available, gzip/Brotli response compression, SSE parser |
| `src/doctor.cpp` | `serane doctor`: offline, read-only install/provider/config/terminal checks (`--json`, `--online`, `--strict`) |
| `src/stream.cpp` | Rebuilds content blocks from SSE events, keeps thinking signatures, strict tool-input parsing |
| `src/responses.cpp` | The Responses API: converts requests and history (its replies are parsed in `stream.cpp`) |
| `src/provider.cpp` | The providers, how serane chooses one, and `serane models` |
| `src/session.cpp` | Saved conversations: an append-only log, with locking and crash recovery |
| `src/ask.cpp` | `serane ask --json`: collects a run and prints it as one object |
| `src/permissions.cpp` | Saved "don't ask again" rules, and trust in MCP server definitions |
| `src/private_keys.cpp` | Removes private key material from what a model is sent |
| `src/usage_report.cpp` | `serane usage` |
| `src/history.cpp` | Shows saved conversations, and turns them into reference for the model |
| `src/handoff.cpp`, `src/repl_handoff.cpp` | `/handoff`: the account another model gets, and switching to it |
| `src/connect.cpp`, `src/credentials.cpp` | `/login` and `/logout`, and the API keys they save |
| `src/model_list.cpp`, `src/repl_models.cpp` | `/model`: every connected provider's models, and switching between them |
| `src/dialog.hpp` | Questions a command asks as it goes, answered in the text interface |
| `src/team_dialog.cpp`, `src/team_file.cpp` | `/team`: setting up the team, and saving it in `team.json` |
| `src/chatgpt.cpp` | Sign in with ChatGPT: PKCE, ID token checks, saved session and refresh |
| `src/agent.cpp` | Agent loop, retries with backoff, approvals, Ctrl-C handling, usage line |
| `src/agent_task.cpp` | Team mode: a task done by another ACP agent, in a private copy (`project_copy.cpp`) |
| `src/roles.cpp` | Team mode: built-in roles, `team.json`, and the configuration each child runs with |
| `src/task_group.cpp` | The `task` tool: checks a group, runs child agents in parallel, enforces their limits |
| `src/feedback.cpp` | Syntax checks after edits, workspace change reports, stale-read notes, the `write_file` guard |
| `src/instructions.cpp` | Finds and loads `AGENTS.md` files |
| `src/login_env.cpp` | Loads the login shell's environment, for `serane acp` and for commands |
| `src/process.cpp` | `bash` and `process`: long-running commands, terminals, saved output |
| `src/ssh.cpp`, `src/ssh_scripts.cpp` | `serane ssh`: the connection, and the scripts that run on the server |
| `src/relay.cpp`, `src/relay_tunnel.cpp` | Pass on a server's model requests, adding the credentials here |
| `src/web.cpp` | `web_search` and `web_fetch`, and the search service behind them |
| `src/tools.cpp`, `src/discovery.cpp` | Local tools, workspace search, outlines and symbol reads |
| `src/patch.cpp` | `apply_patch`: parses Codex-format patches, finds their lines, applies all files or none |
| `src/script.cpp`, `src/agent_exec.cpp` | `exec`: the QuickJS sandbox, and running each call a script makes as a normal tool call |
| `src/read_batch.cpp`, `src/image_context.cpp` | Parallel file reads and request-specific image selection |
| `src/rpc.cpp` | Child processes + newline-delimited JSON-RPC peer (shared by MCP and ACP) |
| `src/mcp_catalog.cpp` | What the model is told about MCP tools: the list, search and definitions |
| `src/mcp.cpp` | MCP client: config, stdio + Streamable HTTP, dual-version lifecycle, tool bridging |
| `src/plugins.cpp`, `src/plugin_prompts.cpp`, `src/plugin_cli.cpp` | Plugins: loading and approving them, skills and commands, `serane plugin` |
| `src/hooks.cpp`, `src/agent_hooks.cpp` | Plugins' hooks: asking their servers, and what the agent does with the answers |
| `src/acp_agent.cpp` | `serane acp`: ACP agent (sessions, streaming updates, permissions, modes, config options) |
| `src/acp_client.cpp` | `serane -a`: ACP client (launchers, auth, permissions, fs, plans, usage) |
| `src/term_ui.cpp`, `src/term_markdown.cpp` | Terminal frontend, and markdown drawn as it arrives |
| `src/writing_progress.cpp`, `src/turn_summary.cpp`, `src/notify.cpp` | Progress of a file being written, a turn's summary line, notifications |
| `src/repl.cpp` | An interactive session: its commands and switching conversations |
| `src/update.cpp` | Looks for a newer release, and installs it with the built-in `install.sh` or Homebrew |
| `src/undo.cpp`, `src/undo_queue.cpp` | Saves the project's files around changes (after one, in the background), and puts them back |
| `src/browser_helper.cpp` | Finds Playwright for browser control, or downloads it once |
| `src/composer.cpp` | The message box: queueing messages, or sending them at once, while serane works |

Claude API defaults: `claude-opus-5-5`, adaptive thinking (summaries shown dimmed), effort `high`, streaming with
`eager_input_streaming` tools, automatic prompt caching and server-side refusal fallbacks.

## Build

Building needs CMake 3.20+, a C++20 compiler and libcurl. For browser control in a source build, run
`npm ci --prefix automation --ignore-scripts` before configuring CMake.

```
git clone https://github.com/davaughnl/Serane.git serane
cd serane
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure
```

The release Linux binary is the static build below. To use `serane` from any folder, install it in a folder on your `PATH`,
and run this again after each build to update it:

```
cmake --install build --prefix ~/.local --strip    # ~/.local/bin/serane
```

### A self-contained Linux binary

For containers, cloud sandboxes and CI machines, serane also builds as one static file that needs nothing installed: libcurl
and mbedTLS are built in from pinned sources, and so is Mozilla's list of root certificates, used when the system has none
(`$SSL_CERT_FILE`, `$SSL_CERT_DIR` or the distribution's bundle are used when present). It runs on any Linux of that
architecture, a bare `busybox` or `scratch` image included. Building it needs [Zig](https://ziglang.org/download) (the
release uses 0.17.1) and CMake, on macOS or Linux:

```
scripts/build-static-linux.sh            # dist/serane-<version>-linux-{x86_64,aarch64}.tar.gz
scripts/build-static-linux.sh aarch64    # one architecture
tests/static/smoke.sh build-linux-x86_64/serane   # on Linux: checks it there and in bare containers (Docker)
```

This is `-DSERANE_STATIC=ON` with `cmake/toolchains/zig-linux-musl.cmake`.

serane keeps its files in `~/.serane`, apart from the gx desktop app's in `~/.gx`, from which all this command reads is
`~/.gx/agents.json`. Its settings start with `SERANE_`.

Sanitizers: `cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DSERANE_SANITIZE=ON`.

## License

[Apache License, Version 2.0](LICENSE); see [NOTICE](NOTICE). Bundled and linked third-party software is listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
