# Changelog

All notable changes to Serane are recorded here, by release version and date.

## Unreleased

- What is typed and not sent is kept and restored after a crash or restart.
- `/rename` and `serane rename` set a conversation's title. `/usage` shows cost, and `serane usage` totals it by day and model.
- `serane ask [--json] "prompt"` runs one prompt for scripts, from the arguments or stdin. `--json` prints one JSON
  object with the reply, tool calls, refused approvals, tokens, cost and error.
- "Don't ask again" is kept per folder across sessions; `/permissions` lists and removes the rules.
- Trust in a project's MCP servers is tied to their definitions; `/mcp` shows and revokes it. Trusted folders ask once more.
- At an approval question, "don't ask again" needs Enter, so a typed instruction that starts with 2 can't save a rule.

## 1.0.0 (2026-12-25)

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
