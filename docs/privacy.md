# Privacy and data flow

Serane runs on your machine. It has no servers, account system, telemetry or analytics. It is free and open source under the
Apache License, Version 2.0: you bring your own provider API key or plan and pay that provider for model use, not Serane.

This table lists everywhere data goes. Anything not listed stays on your computer.

| Data | Goes to | When | How to turn it off |
| --- | --- | --- | --- |
| Prompts, conversation history, tool results the model requests (file contents, command output, images) | The model provider you selected with `-s`, or your local endpoint | Every model request | Use a local model; there is no Serane relay |
| Provider API key or sign-in token | That provider only, as request credentials | Every model request | — |
| Search queries and fetched page addresses | Exa | `web_search` / `web_fetch` calls | `--no-web` or `SERANE_WEB=off` |
| Latest-version lookup (no code, prompts or usage data) | GitHub releases | At session start, at most every 6 hours | `SERANE_UPDATE_CHECK=off` |
| SSH helper binary and browser automation downloads | This project's GitHub releases, checksum-verified | First use of `serane ssh` / `--browser` | Don't use those features |
| MCP tool inputs and results | Your configured MCP servers | When the model calls them | Remove the server from `~/.serane/mcp.json` / `./.mcp.json` |
| Prompts and file contents for a delegated task | The external ACP agent (`-a <id>`) or team-role provider/agent you configured | `-a` sessions and team-mode tasks | Don't use `-a` or team mode |
| Sign-in and model-list requests | ChatGPT sign-in, and the provider whose models or key are checked | `serane login`, `/login`, `serane models` | Don't sign in or list models |
| Update archive download | This project's GitHub releases, checksum-verified | `/update`, or accepting an update | `SERANE_UPDATE_CHECK=off`; don't update |
| Browser snapshots, screenshots, typed text | The conversation, so your model provider and local session log | `--browser` / `--computer-use` sessions, each operation approved | Don't pass those flags; `--no-save` keeps it off disk |
| What the model reads on an SSH server | Your model provider, relayed through your computer (keys never leave it) | `serane ssh` sessions | Don't use `serane ssh` |

## What stays on your machine

Everything under `~/.serane` is local and readable only by you:

- `keys.json`: saved API keys (owner-only permissions, not encrypted)
- `chatgpt.json`: ChatGPT sign-in tokens
- `sessions/`: saved conversations, not encrypted, which can contain anything the model saw, including secrets. `--no-save`
  skips saving.
- `undo/`: undo snapshots, including ignored files such as `.env`, not encrypted. `--no-undo` saves nothing.
- `usage.jsonl`: per-request token counts. `SERANE_USAGE_LOG=off` turns it off.
- `drafts/`: input typed and not yet sent, with private keys removed. `--no-save` keeps none.
- `permissions.json`, `mcp_trust.json`, `trusted`: what you allowed with "Don't ask again" and which project folders and MCP
  servers you trust. Secret values in a server's environment or headers are stored only as digests.
- `models.json`, `mcp.json`, `defaults.json`, `update.json`: configuration and the last update-check result

Private key material is removed from model requests ([what is and isn't caught](../README.md#safety)).

Commands, MCP servers and syntax checks don't get your providers' API keys unless you name them in `SERANE_PASS_KEYS`.

## Approvals are the boundary

Commands are not sandboxed: an approved command runs with your user's permissions. The approval modes (`auto`, `ask`, `read`,
`sudo`) decide what needs confirmation, and reading secret files asks first in every mode. The full policy is in
[SECURITY.md](../SECURITY.md).
