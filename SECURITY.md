# Security policy

Serane is a coding agent that runs on your machine, sends requests to the model provider you choose, and can run commands and
edit files with your approval. [docs/privacy.md](docs/privacy.md) has the full data-flow table.

## Reporting a vulnerability

Report security issues privately, never in a public issue:

- Use GitHub's private vulnerability reporting for this repository (Security tab → "Report a vulnerability"), if it is
  enabled.
- Otherwise, contact the repository owner through GitHub and ask for a private channel before sharing details.

Include what you found, how to reproduce it and the Serane version (`serane --version`), but no real API keys, tokens or
private code. We will acknowledge reports and fix confirmed issues in a new release. There is no bug bounty at this time.

## Supported versions

Only the latest release is supported. Security fixes ship in a new release, and older releases are not patched.

## What leaves your machine

Serane has no servers of its own and sends no telemetry or analytics. Traffic goes only to services you configure or invoke:

- **Your model provider** (selected with `-s`, or a local endpoint you configured) receives your prompts, the conversation
  history and the tool results the model asks for (file contents, command output, images, web results), under its own privacy
  policy.
- **Exa** receives the search queries and addresses of `web_search` and `web_fetch`, not your files. `--no-web` or
  `SERANE_WEB=off` turns them off.
- **GitHub** is asked for the latest release version at most every 6 hours, with no code, prompts or usage data.
  `SERANE_UPDATE_CHECK=off` turns this off.
- **Downloads you trigger:** the SSH helper binary and the browser automation bundle come from this project's releases on
  first use, checked against published checksums.
- **MCP servers and plugins** receive whatever you configure them to receive. A project's MCP configuration asks for trust
  per folder, and again when a server's definition changes. Saved "don't ask again" rules and trusted definitions are in
  `~/.serane` (`0600`), never in the project.
- **External ACP agents and team-mode children** (`-a claude`, team roles on another provider or agent) receive the prompts
  and file contents their task needs, under that agent's or provider's privacy policy.

## Keys and local data

- API keys saved with `/login` are in `~/.serane/keys.json`, created owner-only (`0600` in a `0700` folder) and not
  encrypted. ChatGPT sign-in tokens are in `~/.serane/chatgpt.json`.
- Commands, MCP servers and syntax checks don't get your providers' API keys unless you name them in `SERANE_PASS_KEYS`.
- Private key material (PEM and OpenSSH key blocks, and lines printed with a key file's name) is removed from model
  requests, file reads and searches. Re-encoded or cut-up keys, PuTTY `.ppk` files and what another agent reads itself are
  not caught.
- Saved conversations are in `~/.serane/sessions`, readable only by you and not encrypted. They can contain anything the
  model saw, including secrets. `--no-save` keeps a conversation off disk.
- Undo snapshots are in `~/.serane/undo`. They include ignored files such as `.env`, so they hold another copy of any secrets
  in them, unencrypted. Delete the folder while Serane isn't running, or use `--no-undo` to save nothing.
- Token counts per request are logged to `~/.serane/usage.jsonl` (`SERANE_USAGE_LOG=off` turns that off). Nothing is
  uploaded.

## Approvals and sandboxing

- The approval modes (`auto`, `ask`, `read`, `sudo`) control what runs without asking. Approvals show the whole command, diff
  or tool input. Reading secret files (`.env`, private keys, saved conversations) asks first in every mode.
- Commands are **not sandboxed**: an approved command runs with your user's permissions, and a recursive search can surface a
  secret file it wasn't given by name. Treat approvals as the security boundary.
- Browser (`--browser`) and computer use (`--computer-use`) are off unless a session starts with those flags. In `ask` and
  `auto` modes every automation operation, screenshots included, needs its own approval. Screenshots and page snapshots enter
  the conversation, so they can reach your model provider and the local session log; use `--no-save` for sensitive sessions.
  Computer use needs macOS Accessibility and Screen Recording permission for the helper, which you grant in System Settings.
- `serane ssh` keeps your keys on your computer: the remote copy sends model requests back through the SSH connection, and
  your computer adds the key, only for the provider you started with. Someone who controls the server can't read your key,
  but can make model requests through the open session, capped by `--max-requests`.

## Verifying downloads

Releases publish `SHA256SUMS` next to the archives, and `install.sh` verifies checksums before installing.
