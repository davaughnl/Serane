# Rex plugin for pikachu

Split panes in the [Rex](https://www.superlogical.com/rex) terminal, next to the conversation.

```sh
pikachu plugin add ./plugins/rex      # in a copy of pikachu's repository
```

It needs `python3` (3.9 or later) and nothing else. New sessions use it.

| Type | |
|---|---|
| `/pane [id]` | a background process's output as it grows, below pikachu; the newest process if there is no id. More of them share the row |
| `/pane close [id]` | closes it, or all of them. The processes go on |
| `/diff` | what changed since the last commit, new files included, on the right in `less`; `q` closes it |

Or ask: "run the dev server and show it in a pane". The plugin gives the model two tools for that, and a skill that says how
and when to use them: only when you ask. The model's panes don't take the keyboard; `/diff`, and `/pane` for a pane that is
open already, do.

- pikachu still owns the process, so `/stop` and the model work as before. The pane says how the process ended, and stays open
  until you type `q` in it. One that ended can still be shown, while its log is kept (the last 20).
- A process's pane shows whole lines without colors, as the log has them. pikachu keeps the first 16 MB of a log.
- `/diff` is as of when you typed it.
- Only panes that the plugin opened are closed. That happens when pikachu exits, also if it crashes; a process's pane also
  closes after `/clear`.
- Outside Rex, and inside tmux or screen, the commands say so and the model gets no tools.

Rex's tabs showing what pikachu is doing, and Rex bringing conversations back, are part of pikachu itself: see
[docs/rex.md](../../docs/rex.md).
