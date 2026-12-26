# Migrating to Serane

Install Serane with `brew install davaughnl/tap/serane`, the install script,
or build it from source. It is free and open source under Apache-2.0, and you
bring your own provider key or plan.

## First five minutes

```sh
brew install davaughnl/tap/serane
# or: curl -fsSL https://raw.githubusercontent.com/davaughnl/Serane/master/install.sh | sh
serane -s openai
```

In the session, use `/login` to sign in with ChatGPT or save a provider key,
then `/model` to choose a model. Ask a read-only question first, then try a
small edit and `/undo`.

## Command mapping

| Habit from another agent | Serane |
|---|---|
| Start an interactive session | `serane` |
| Run one task | `serane "Explain the tests"` |
| Choose a provider | `serane -s openai` |
| Choose provider and model | `serane -s openai -m <model>` |
| List a provider's models | `serane models -s openai` |
| Drive another installed agent | `serane -a claude` or `serane -a codex` |
| Run Serane as an editor agent | `serane acp` |
| Undo the last turn's file changes | `/undo` in a session, or `serane undo` |
| Browse or resume conversations | `/history`, `/resume` |
| Change approvals | `/approvals`, or `--approvals auto\|ask\|read\|sudo` |

Provider selection is **`-s`, not `-p`**. Serane rejects `-p` as an unknown
option; do not carry over a `-p` provider habit from another CLI. The long
form is `--provider`. The separate `-a` flag selects another ACP agent.

Examples:

```sh
serane -s openai "Review my diff"
serane -s anthropic -m <model> -e high "Find the failing test"
serane --approvals ask "How do I run the tests?"
```

## Config and environment

| Purpose | Serane location |
|---|---|
| State and saved settings | `~/.serane/` |
| Saved provider keys | `~/.serane/keys.json` |
| Custom/local models | `~/.serane/models.json` |
| Alternate models file | `SERANE_MODELS_FILE` |
| Default provider | `SERANE_PROVIDER` |
| Approval default | `SERANE_APPROVALS` |
| Undo and sessions | `~/.serane/undo`, `~/.serane/sessions` |

SERANE-specific environment variables use the `SERANE_` prefix. Provider keys
keep their provider names, such as `OPENAI_API_KEY` and `ANTHROPIC_API_KEY`;
an environment key wins over a saved key. Do not put keys in source code or
editor settings merely to make an agent start.

Project instructions live in `AGENTS.md`. MCP configuration and project trust
are covered in the [FAQ](faq.md). For editors, see
[Serane in Zed over ACP](acp-zed.md).

## Concepts that may differ

- **Approvals are not a sandbox.** Choose `ask` while learning a codebase.
  `-y`/`sudo` runs tools without approval prompts; use it only in an
  appropriately isolated environment.
- **Undo is file-focused.** Serane snapshots project files around changes,
  but cannot undo pushes, deployments, or other outside effects.
- **Tools load lazily by default.** Core tools are sent every request;
  less-used tools are described on demand, keeping the fixed prefix near
  1,893 estimated tokens in the default configuration.
- **Team mode is opt-in.** Use `/team` or `--team`; teammates can use a
  connected provider or another installed ACP agent.
- **Windows uses WSL2.** There is no native Windows build; build and run the
  Linux version inside WSL2.
