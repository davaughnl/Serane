# FAQ and troubleshooting

No release is published yet, so [build Serane from source](../README.md#quick-start), then run `serane -s openai`.
Serane is free and open source under Apache-2.0; you pay your model provider, not Serane.

## Why does `serane` run an old build, or not run at all?

Check which executable your shell finds:

```sh
command -v serane
serane --version
```

`./build/serane` isn't on `PATH` by itself. Add it for the current shell with `export PATH="$PWD/build:$PATH"`, or install
the build under `~/.local` and make sure `~/.local/bin` is on `PATH`. A copy that appears earlier on `PATH` shadows the build
you meant to test.

## Why is no provider connected?

Start `serane`, run `/login`, then `/model`. You can sign in with ChatGPT or save a provider API key, kept in
`~/.serane/keys.json` and readable only by you. Environment keys such as `OPENAI_API_KEY` and `ANTHROPIC_API_KEY` win over
saved ones.

Select a provider explicitly with `-s`, not `-p`:

```sh
serane models -s openai
serane -s openai "Explain the tests"
```

## Why did undo refuse to save?

Undo needs Git and enough free disk space. Saves live in `~/.serane/undo`, outside the project. They include ignored files
such as `.env`, unencrypted; use `--no-undo` if that isn't acceptable. Ignored folders such as `node_modules`, and files over
50 MB, aren't saved.

## Why aren't my MCP servers running?

Check the MCP configuration for parse errors, and that you trusted the project folder when Serane asked. A project's
configuration can choose commands and tools, so it doesn't run just because a repository contains it. `/mcp` in a session
shows server status and what is trusted (a changed `.mcp.json` is asked about again), and `serane mcp` lists the configured tools.

## Why did it stop asking about a command?

You chose "Don't ask again" for it in this folder. `/permissions` lists the rules and `/permissions remove <number>|all`
drops them.

## Where did my half-typed message go?

Start `serane` in the same folder. Unsent input is restored there after a crash or a closed terminal, and is not sent until
you press Enter.

## Does Serane phone home?

There is no telemetry. Traffic goes to your model provider, to Exa for web search, to the MCP/ACP services you configured,
and to the update check. [Privacy](privacy.md) has the data-flow table and opt-outs such as `--no-web`, `SERANE_WEB=off` and
`SERANE_UPDATE_CHECK=off`.

## How do updates work?

There is no release to update to yet. Once one is published, this applies.

Serane checks for a new release when a session starts, at most once every 6 hours, and `/update` installs it (Homebrew
installs update with `brew upgrade`). If no update is offered, check that GitHub is reachable and that `SERANE_UPDATE_CHECK`
isn't `off`.

## Can I use it on Windows?

There is no native Windows build. Run the Linux version inside WSL2.

## Where is my configuration?

Under `~/.serane/`, including `keys.json`, `models.json`, sessions and undo saves. `SERANE_MODELS_FILE` selects a different
models file. Serane's environment variables start with `SERANE_`.

## How do I use Serane in an editor?

Run `serane acp` from an ACP client. For Zed, see [Serane in Zed over ACP](acp-zed.md). To drive another installed agent from
Serane instead, use `serane -a claude`, `serane -a codex` or another configured agent ID.
