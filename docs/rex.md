# pikachu in Rex

pikachu reports two things to [Rex](https://www.superlogical.com/rex) with escape sequences, and opens panes when you ask for them.
Nothing needs to be installed.

## Status

Tabs and the session picker show whether pikachu works, needs your approval, has finished or has failed. It is on in Rex.
`PIKACHU_STATUS=off` turns it off, along with the resume command, and `PIKACHU_STATUS=on` sends the status to any terminal.

| pikachu | Reported (OSC 7501) |
|---|---|
| waits for a message, or you stopped it | `idle` |
| works | `working`, with the tool call it makes |
| asks for an approval | `blocked`, `kind=permission`, with what it asks |
| asks something for a command, such as `/login` | `blocked`, `kind=question`, or `auth` for an API key |
| has answered | `done`, with the first line of the reply |
| stopped at an error or a limit | `error` |
| runs a child agent (team mode) | `working`, as `team/<task>` |

## Bringing conversations back

pikachu reports `pikachu --session <id> --approvals <mode>` (OSC 7577) as soon as a conversation is saved, and again when you
open another one. Rex runs it after a restart if a rule trusts it. Add this to `~/.config/rex/init.lua`, then run
`rex config reload`:

```lua
rex.set("resume.trust.pikachu", {
  command = { "pikachu", "--session", rex.match.name, "--approvals", { "ask", "auto" } },
  flags = {
    ["--approvals"] = { "drop", values = 1 },
    ["--yolo"] = "drop", ["-y"] = "drop",
    ["--continue"] = "drop", ["-c"] = "drop", ["--resume"] = "drop", ["-r"] = "drop", ["--fork"] = "drop",
    ["--at"] = { "drop", values = 1 }, ["--attach"] = { "drop", values = 1 }, ["--session"] = { "drop", values = 1 },
    ["--provider"] = { "drop", values = 1 }, ["-p"] = { "drop", values = 1 },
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

- Rex adds the options marked `keep` that pikachu was started with. It doesn't bring back a pikachu that was started with an
  option the rule doesn't list.
- `--yolo` is never brought back: such a conversation returns in `auto` mode.
- Start it as `pikachu`. Rex 1.0.1 doesn't match a program started by its path, such as `./build/pikachu`, with a rule that
  has only its name. Put the full path in `command` for that.
- `/exit` and Ctrl-D take the command back, so a conversation you quit stays closed.
- `rex block call -b "$REX_BLOCK" program_resume_records` shows what Rex has, and why it doesn't trust it.

pikachu takes the terminal's token (`OSC7577_TOKEN`) out of its environment when it starts, so commands the model runs can't
use it to have Rex start something later.

## Panes

| Command | Pane |
|---|---|
| `/ps open [id]` | a process's output, below pikachu, without taking the keyboard; the newest process if there is no id. More of them share the row |
| `/ps close [id]` | closes it, or all of them; the processes go on |
| `/diff` | what changed since the last commit, new files included, on the right in `less`; `q` closes it |

- pikachu still owns the process, so `/stop`, wakes and the model work as before. The pane says how the process ended and stays
  open; `q` closes it. One that ended can still be opened, while its log is kept (the last 20).
- The pane shows whole lines without colors, as the log has them. A log keeps the first 16 MB.
- pikachu closes only panes that it opened. They close when it exits; a process's pane also does if pikachu crashes, and after `/clear`.
- It runs Rex's own `rex` command (from `REX_BIN_DIR`, else `PATH`) for this.
