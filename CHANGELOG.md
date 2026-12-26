# Changelog

All notable changes to Serane are recorded here, by release version and date.

## 1.0.0

- Long replies wrap at word boundaries, only the first few lines of the model's thinking are shown, and a mistyped
  `/command` is reported instead of going to the model.
- `/help` lists native session commands and plugins. Shell commands have their own `--help`, and invalid local slash
  commands show usage instead of going to the model or connected ACP agent.
- Use `serane sessions list` or `serane sessions show <chat>` to list or inspect conversations, `/history --all` to list
  every folder, and `/permissions revoke <number>|all` to revoke saved rules. Older spellings still work.

- Skills load from `~/.serane/skills`, `~/.agents/skills` and a trusted project's skill folders; `/skills` lists them.
- Nested `AGENTS.md` files also load for search hits and files a command names.
- Commands get your login shell's environment.
- What is typed and not sent is kept and restored after a crash or restart.
- `/rename` and `serane rename` set a conversation's title. `/usage` shows cost, and `serane usage` totals it by day and model.
- `serane ask [--json] "prompt"` runs one prompt for scripts, from the arguments or stdin. `--json` prints one JSON
  object with the reply, tool calls, refused approvals, tokens, cost and error.
- "Don't ask again" is kept per folder across sessions; `/permissions` lists and removes the rules.
- Trust in a project's MCP servers is tied to their definitions; `/mcp` shows and revokes it. Trusted folders ask once more.
- At an approval question, "don't ask again" needs Enter, so a typed instruction that starts with 2 can't save a rule.

### Security

- Private key material is removed from model requests, file reads and searches.
- `cp`, `mv` and `chmod` ask before following a link out of the project, and shortened `git rebase --exec` options ask.
- Reading `/proc/*/environ` asks.
- Typing an instruction at an approval no longer approves it: `y`, `a` and `n` need Enter.
- Trusting a project's `team.json` no longer trusts its `.mcp.json`.
- Plugin MCP servers passed to another agent keep their folder.

### Fixed

- A command printing fast enough could ignore its time limit.
- Reading a pipe or device froze the agent.
- `apply_patch` moves keep the file's permissions, and mixed line endings are kept.
- A rejected request is no longer resent unchanged after the long cache lifetime is dropped.
- An expired web MCP session is renewed, and the browser helper recovers after Chrome closes.
- `<input>` buttons have names in page snapshots.
- Plugin install no longer counts `.git` toward the size limit.
- `install.sh` handles a relative install folder and keeps the old copy until the new one is in place.
- With Groq's free tier, a reply that is too large for its tokens-per-minute limit is asked for again, shorter.
- `apply_patch` accepts lines copied with `read_file`'s line numbers, when the numbers match the file.
- Approval modes: `auto`, `ask`, `read` and `sudo` (`--sudo`, `-y`, `--approvals sudo`, `$SERANE_APPROVALS`, `/approvals`).
- Serane identity: a lowercase `serane` wordmark with a teal cursor bar, and a text-only interface.
- The command is `serane`, and `-s` / `--provider` picks the provider (`serane -s openai`). The old `-p` flag is gone.
- Configuration lives in `~/.serane` (including `~/.serane/models.json`), and environment variables start with `SERANE_`
  (including `SERANE_MODELS_FILE`). No old names are read as a fallback.
- Multiple providers (ChatGPT-plan sign-in, API keys or local models), team/subagent modes, undo/restore, SSH sessions, Exa
  web search, MCP, ACP, and optional browser and computer use.
- Node.js SDK in `sdk/`. It is not on npm yet, and will be published only when it is ready for customers.
- Public documentation: Homebrew, the install script, releases, and the SDK in `sdk/`.
- Trust documentation: [SECURITY.md](SECURITY.md) and [docs/privacy.md](docs/privacy.md).
