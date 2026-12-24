# Changelog

All notable changes to SERANE are recorded here. SERANE is in private
preview and has not had a public release yet, so there are no released
versions to list.

## Unreleased (private preview)

- SERANE identity: clean horizon/orbit pixel interface with the SERANE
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
- Honest private-preview documentation: build from source with
  repository access today; public installers, Homebrew, releases, and
  the SDK come at launch.
- Trust documentation: [SECURITY.md](SECURITY.md) and
  [docs/privacy.md](docs/privacy.md).

Public releases, once they begin, will be listed here with their
version numbers and dates.
