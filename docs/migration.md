# Migrating to Serane

Serane is free and open source under Apache-2.0, and you bring your own provider key or plan. No release is published
yet, so build it from source.

## First five minutes

```sh
git clone https://github.com/davaughnl/Serane.git serane && cd serane
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build --parallel
./build/serane -s openai
```

Put `serane` on your `PATH` as [the README](../README.md#build) shows.

Use `/login` to sign in with ChatGPT or save a provider key, then `/model` to choose a model. Ask a read-only question first,
then try a small edit and `/undo`.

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
| Script one task with JSON output | `serane ask --json "..."` |
| Name a conversation | `/rename <title>` |
| Manage "don't ask again" rules | `/permissions` |
| Use skills | `SKILL.md` folders in `~/.serane/skills` or `~/.agents/skills`, then `/skills` |
| Change approvals | `/approvals`, or `--approvals auto\|ask\|read\|sudo` |

The provider flag is **`-s` (long form `--provider`), not `-p`**, which Serane rejects as an unknown option. `-a` selects
another ACP agent.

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

Serane's own variables start with `SERANE_`. Provider keys keep their provider names, such as `OPENAI_API_KEY` and
`ANTHROPIC_API_KEY`, and win over saved keys. Don't put keys in source code or editor settings just to make an agent start.

Project instructions go in `AGENTS.md`. The [FAQ](faq.md) covers MCP configuration and project trust, and
[Serane in Zed over ACP](acp-zed.md) covers editors.

## Concepts that may differ

- **Approvals are not a sandbox.** Choose `ask` while learning a codebase. `-y`/`sudo` runs tools without asking, so use it
  only in a suitably isolated environment.
- **Undo is file-focused.** Serane snapshots project files around changes, but can't undo pushes, deployments or other
  outside effects.
- **Tools load lazily by default.** Core tools go with every request and less-used ones are described on demand, which keeps
  the default fixed prefix near 1,893 estimated tokens.
- **Team mode is opt-in.** Use `/team` or `--team`. Teammates can use a connected provider or another installed ACP agent.
- **Windows uses WSL2.** There is no native Windows build; build and run the Linux version inside WSL2.
