# serane in Rex

serane reports two things to [Rex](https://www.superlogical.com/rex) with escape sequences. Nothing needs to be installed.

## Status

Tabs and the session picker show whether serane works, needs your approval, has finished or has failed. It is on in Rex.
`SERANE_STATUS=off` turns it off, along with the resume command, and `SERANE_STATUS=on` sends the status to any terminal.

| serane | Reported (OSC 7501) |
|---|---|
| waits for a message, or you stopped it | `idle` |
| works | `working`, with the tool call it makes |
| asks for an approval | `blocked`, `kind=permission`, with what it asks |
| asks something for a command, such as `/login` | `blocked`, `kind=question`, or `auth` for an API key |
| has answered | `done`, with the first line of the reply |
| stopped at an error or a limit | `error` |
| runs a child agent (team mode) | `working`, as `team/<task>` |

## Bringing conversations back

serane reports `serane --session <id> --approvals <mode>` (OSC 7577) as soon as a conversation is saved, and again when you
open another one. Rex runs it after a restart if a rule trusts it. Add this to `~/.config/rex/init.lua`, then run
`rex config reload`:

```lua
rex.set("resume.trust.serane", {
  command = { "serane", "--session", rex.match.name, "--approvals", { "auto", "ask", "read" } },
  flags = {
    ["--approvals"] = { "drop", values = 1 },
    ["--sudo"] = "drop", ["-y"] = "drop",
    ["--continue"] = "drop", ["-c"] = "drop", ["--resume"] = "drop", ["-r"] = "drop", ["--fork"] = "drop",
    ["--at"] = { "drop", values = 1 }, ["--attach"] = { "drop", values = 1 }, ["--session"] = { "drop", values = 1 },
    ["--provider"] = { "drop", values = 1 }, ["-s"] = { "drop", values = 1 },
    ["--model"] = { "drop", values = 1 }, ["-m"] = { "drop", values = 1 },
    ["--effort"] = { "drop", values = 1 }, ["-e"] = { "drop", values = 1 },
    ["--max-turns"] = { "keep", values = 1 }, ["--max-wakes"] = { "keep", values = 1 }, ["--compact-at"] = { "keep", values = 1 },
    ["--team"] = "keep", ["--no-team"] = "keep", ["--websocket"] = "keep", ["--no-websocket"] = "keep",
    ["--browser"] = "keep", ["--computer-use"] = "keep", ["--plain"] = "keep", ["--no-color"] = "keep",
    ["--no-mcp"] = "keep", ["--no-undo"] = "keep", ["--no-wake"] = "keep", ["--no-watch"] = "keep",
    ["--no-feedback"] = "keep", ["--no-compact"] = "keep", ["--no-thinking"] = "keep", ["--no-fallback"] = "keep",
    ["--no-instructions"] = "keep",
  },
})
```

- Rex adds the options marked `keep` that serane was started with. It doesn't bring back a serane that was started with an
  option the rule doesn't list.
- `--sudo` is never brought back: such a conversation returns in `auto` mode.
- Start it as `serane`. Rex 1.0.1 doesn't match a program started by its path, such as `./build/serane`, with a rule that
  has only its name. Put the full path in `command` for that.
- `/exit` and Ctrl-D take the command back, so a conversation you quit stays closed.
- `rex block call -b "$REX_BLOCK" program_resume_records` shows what Rex has, and why it doesn't trust it.

serane takes the terminal's token (`OSC7577_TOKEN`) out of its environment when it starts, so commands the model runs can't
use it to have Rex start something later.

## Panes

Split panes for process output and changes are a plugin: `serane plugin add ./plugins/rex`. See
[its README](../plugins/rex/README.md).
