# FAQ and troubleshooting

Install Serane with `brew install davaughnl/tap/serane`, the install script,
or build it from source, then run `serane -s openai`. Serane is free and open
source under Apache-2.0; you pay your model provider, not Serane.

## Why does `serane` run an old build, or not run at all?

Check which executable your shell finds:

```sh
command -v serane
serane --version
```

A build in `./build/serane` is not automatically on `PATH`. Add that folder
for the current shell with `export PATH="$PWD/build:$PATH"`, or install the
build under `~/.local` and make sure `~/.local/bin` is on `PATH`. If another
copy appears first, it shadows the build you meant to test.

## Why is no provider connected?

Start `serane`, run `/login`, then `/model`. You can sign in with ChatGPT or
save a provider API key. Keys are stored in `~/.serane/keys.json`, readable
only by you. Environment keys such as `OPENAI_API_KEY` and
`ANTHROPIC_API_KEY` win over saved keys.

Select a provider explicitly with `-s`, not `-p`:

```sh
serane models -s openai
serane -s openai "Explain the tests"
```

## Why don't I see the pixel interface?

The pixel interface is available in supported terminals such as Rex, Ghostty,
kitty and WezTerm; other terminals use the text interface. `--plain` or
`SERANE_UI=plain` forces text. `SERANE_UI=pixel` tries the pixel interface in
any terminal. Multiplexers and unsupported terminal features can prevent it
from appearing, in which case the text interface remains fully supported.

## Why did undo refuse to save?

Undo needs Git installed and enough free disk space for snapshots. Saves live
in `~/.serane/undo`, outside the project. They include ignored files such as
`.env`, unencrypted, so use `--no-undo` when that is not acceptable. Ignored
folders such as `node_modules` and files over 50 MB are not saved.

## Why aren't my MCP servers running?

Check the MCP configuration for parse errors and confirm the project folder is
trusted where Serane asks for trust. Project configuration can choose commands
and tools, so it is not run merely because a repository contains it. In a
session, `/mcp` shows server status; `serane mcp` lists configured tools.

## Does Serane phone home?

There is no telemetry. Network traffic goes to the model provider you choose,
Exa when web search is used, configured MCP/ACP services, and the update
check. See [Privacy](privacy.md) for the data-flow table and opt-outs such as
`--no-web`, `SERANE_WEB=off`, and `SERANE_UPDATE_CHECK=off`.

## How do updates work?

Serane checks for a new release at session start, at most once every 6 hours.
`/update` installs it; Homebrew installs update with `brew upgrade`. If no
update is offered, check that `SERANE_UPDATE_CHECK` is not set to `off` and
that GitHub is reachable.

## Can I use it on Windows?

There is no native Windows build. Run the Linux version inside WSL2.

## Where is my configuration?

State lives under `~/.serane/`, including `keys.json`, `models.json`,
sessions and undo saves. Set `SERANE_MODELS_FILE` to use a different models
file. SERANE-specific environment variables use the `SERANE_` prefix.

## How do I use Serane in an editor?

Run `serane acp` through an ACP client. For Zed, follow
[Serane in Zed over ACP](acp-zed.md). To drive another installed agent from
Serane instead, use `serane -a claude`, `serane -a codex`, or another
configured agent ID.
