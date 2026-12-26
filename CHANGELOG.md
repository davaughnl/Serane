# Changelog

All notable changes to Serane are recorded here.

## 1.0.0 (2026-12-25)

- Version 1.0.0. Approval modes are `auto`, `ask`, `read` and `sudo`
  (`--sudo`, `-y`, `--approvals sudo`, `$SERANE_APPROVALS`, `/approvals`).
- Serane identity: clean horizon/orbit pixel interface with the Serane
  wordmark, matching site hero and README screenshot.
- Command is `serane`; provider selection is `-s` / `--provider`
  (for example `serane -s openai`). The old `-p` provider flag is gone.
- Configuration in `~/.serane` (including `~/.serane/models.json`);
  environment variables use the `SERANE_` prefix, including
  `SERANE_MODELS_FILE`. No old names are read as a fallback.
- Multi-provider support with ChatGPT-plan sign-in or API keys, local
  models, team/subagent modes, undo/restore, SSH sessions, Exa web
  search, MCP, ACP, and optional browser/computer use.
- Node.js SDK in `sdk/` (not published to npm yet; it will be
  published only when it is ready for customers).
- Public documentation: Homebrew, install script, releases, and the
  SDK in `sdk/`.
- Trust documentation: [SECURITY.md](SECURITY.md) and
  [docs/privacy.md](docs/privacy.md).

Releases are listed here with their version numbers and dates.
