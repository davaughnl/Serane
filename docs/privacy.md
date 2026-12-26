# Privacy and data flow

Serane runs on your machine. It has no servers of its own, no account
system, and no telemetry or analytics. It is free and open source under
the Apache License, Version 2.0; you bring your own provider API key or
plan and pay that provider for model use, not Serane.

The table below is the complete list of where data goes. Anything not
listed does not leave your computer.

| Data | Goes to | When | How to turn it off |
| --- | --- | --- | --- |
| Prompts, conversation history, tool results the model requests (file contents, command output, images) | The model provider you selected with `-s`, or your configured local endpoint | Every model request | Use a local model; there is no Serane relay |
| Provider API key or sign-in token | That provider only, as request credentials | Every model request | — |
| Search queries and fetched page addresses | Exa | `web_search` / `web_fetch` calls | `--no-web` or `SERANE_WEB=off` |
| Latest-version lookup (no code, prompts, or usage data) | GitHub releases | At most every 6 hours at session start | `SERANE_UPDATE_CHECK=off` |
| SSH helper binary / browser automation download | This project's GitHub releases, checksum-verified | First use of `serane ssh` / `--browser` | Don't use those features |
| MCP tool inputs and results | The MCP servers you configured | When the model calls them | Remove the server from `~/.serane/mcp.json` / `./.mcp.json` |
| Prompts and file contents for a delegated task | The external ACP agent (`-a <id>`) or team-role provider/agent you configured | `-a` sessions and team-mode tasks | Don't use `-a` or team mode |
| Sign-in and model-list requests | ChatGPT sign-in, and the provider whose models or key are being checked | `serane login`, `/login`, `serane models` | Don't sign in or list models |
| Update archive download | This project's GitHub releases, checksum-verified | When you run `/update` or accept an update | `SERANE_UPDATE_CHECK=off`; don't update |
| Browser snapshots, screenshots, typed text | Into the conversation, then to your model provider and local session log | `--browser` / `--computer-use` sessions, each operation approved | Don't pass those flags; `--no-save` keeps it off disk |
| What the model reads on an SSH server | Your model provider, relayed through your computer (keys never leave it) | `serane ssh` sessions | Don't use `serane ssh` |

## What stays on your machine

Everything under `~/.serane` is local and readable only by you:

- `keys.json` — saved API keys (owner-only permissions, not encrypted)
- `chatgpt.json` — ChatGPT sign-in tokens
- `sessions/` — saved conversations; can contain anything the model
  saw, including secrets; not encrypted. `--no-save` skips saving.
- `undo/` — undo snapshots, including ignored files such as `.env`;
  not encrypted. `--no-undo` saves nothing.
- `usage.jsonl` — local per-request token counts.
  `SERANE_USAGE_LOG=off` turns it off.
- `models.json`, `mcp.json`, `defaults.json`, `update.json` —
  configuration and the last update-check result.

Commands, MCP servers, and syntax checks do not receive your
providers' API keys unless you name them in `SERANE_PASS_KEYS`.

## Approvals are the boundary

Commands are not sandboxed; an approved command runs with your user's
permissions. Approval modes (`auto`, `ask`, `read`, `sudo`) decide what
needs your confirmation, and reading secret files asks first in every
mode. See [SECURITY.md](../SECURITY.md) for the full policy.
