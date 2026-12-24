# Security policy

SERANE is a coding agent that runs on your machine, sends requests to the
model provider you choose, and can run commands and edit files with your
approval. This page says what to expect and how to report a problem.
[docs/privacy.md](docs/privacy.md) has the full data-flow table.

## Reporting a vulnerability

Please report security issues privately, not in a public issue:

- Use GitHub's private vulnerability reporting for this repository
  (Security tab → "Report a vulnerability"), if it is enabled.
- If that is not available, contact the repository owner through GitHub
  and ask for a private channel before sharing details.

Include what you found, how to reproduce it, and the SERANE version
(`serane --version`). Please do not include real API keys, tokens, or
private code in a report. We will acknowledge reports and fix confirmed
issues in a new release; there is no bug bounty at this time.

## Supported versions

SERANE is in private preview and has not had a public release yet.
Only the latest build from `master` is supported. Once public releases
begin, security fixes will land in the latest release; older releases
will not be patched.

## What leaves your machine

SERANE has no servers of its own and sends no telemetry or analytics.
Network traffic goes only to services you configure or invoke:

- **Your model provider.** Your prompts, the conversation history, and
  the tool results the model asks for (file contents, command output,
  images, web results) go to the provider you selected with `-s`, or to
  a local model endpoint if you configured one. That provider's privacy
  policy applies to what it receives.
- **Exa (web search).** `web_search` and `web_fetch` send the search
  queries and the addresses being read to Exa, not your files. Turn
  them off with `--no-web` or `SERANE_WEB=off`.
- **Update check.** At most every 6 hours, SERANE asks GitHub for the
  latest release version. No code, prompts, or usage data are sent.
  Turn it off with `SERANE_UPDATE_CHECK=off`. During the private
  preview there is no public release, so the check finds nothing.
- **Downloads you trigger.** The SSH helper binary and the browser
  automation bundle are downloaded from this project's releases on
  first use and checked against published checksums. During the
  private preview these downloads cannot work until launch.
- **MCP servers and plugins you configure** receive whatever you
  configure them to receive. Project MCP configuration asks for trust
  once per folder.

## Keys and local data

- API keys you save with `/login` are kept in `~/.serane/keys.json`,
  created with owner-only permissions (`0600` in a `0700` folder).
  They are not encrypted. ChatGPT sign-in tokens are kept in
  `~/.serane/chatgpt.json`.
- Commands, MCP servers, and syntax checks do not receive your
  providers' API keys unless you name them in `SERANE_PASS_KEYS`.
- Saved conversations live in `~/.serane/sessions`, readable only by
  you, not encrypted, and can contain anything the model saw,
  including secrets. Use `--no-save` to keep a conversation off disk.
- Undo snapshots live in `~/.serane/undo`. They include ignored files
  such as `.env`, so they hold another copy of any secrets in them.
  They are not encrypted. Delete that folder while SERANE is not
  running, or use `--no-undo` to save nothing.
- Token counts per request are logged locally to
  `~/.serane/usage.jsonl`; `SERANE_USAGE_LOG=off` turns that off.
  Nothing is uploaded.

## Approvals and sandboxing

- Approval modes (`ask`, `read`, `auto`, `yolo`) control what runs
  without asking. Approvals show the whole command, diff, or tool
  input. Reading secret files (`.env`, private keys, saved
  conversations) asks first in every mode.
- Commands are **not sandboxed**: a command you approve runs with your
  user's permissions, and a recursive search can surface a secret file
  it was not given by name. Treat approvals as the security boundary.
- Browser (`--browser`) and computer use (`--computer-use`) are off
  unless you start a session with those flags. In `ask` and `auto`
  modes every automation operation, including screenshots, needs its
  own approval. Screenshots and page snapshots enter the conversation
  and can reach your model provider and the local session log; use
  `--no-save` for sensitive sessions. Computer use requires macOS
  Accessibility/Screen Recording permission for the helper, which you
  grant in system settings.
- `serane ssh` keeps your keys on your computer: the remote copy sends
  model requests back through the SSH connection, and your computer
  adds the key, only for the provider you started with. Someone who
  controls the server cannot read your key, but can make model
  requests through the open session, capped by `--max-requests`.

## Verifying downloads

At launch, releases will publish `SHA256SUMS` alongside the archives,
and `install.sh` verifies checksums before installing. Until then,
build from source from a checkout you trust.
