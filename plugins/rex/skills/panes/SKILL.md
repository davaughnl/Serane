---
name: panes
description: Shows things in split panes of the Rex terminal. Use it when the user asks for a pane or split, or to watch a process or see the changes next to the conversation.
---
# Panes in Rex

The user sees panes next to this conversation. Open one only when they ask for it, never on your own: it takes room from what
they are reading. If a pane would help, say that they can type `/pane` (a process's output) or `/diff` (the changes).

## A process's output, or the changes

Use the `mcp` tool with these (server `rex`):

- `mcp__rex__open_pane` with `{"show": "process", "id": 1}` or `{"show": "diff"}`
- `mcp__rex__close_pane` with the same input. The process goes on.

To run something the user wants to watch, such as a dev server, **start it with `bash` as usual**, with a short `wait_ms` so
that it becomes a background process, then open its pane. Don't start it inside a pane: you couldn't check on it, wait for
it or stop it with the `process` tool.

The pane is for the user. What you need from the output, read with the `process` tool. The diff is as of when it was opened:
open it again after more changes.

If those tools aren't there, pikachu isn't running in Rex, or it is inside tmux or screen. Say so instead of trying other ways.

## Anything else

For something only the user will work with, such as `htop`, a shell or an editor, use Rex's own command in `bash`:

```sh
rex split -b "$REX_BLOCK" --split=right --ratio 40 --focus=false --label htop --json -- htop
```

- `--split` is `right`, `left`, `above` or `below`. `--ratio` is the new pane's share, in percent.
- Always pass `-b "$REX_BLOCK"`, which is this conversation's pane. Without it, Rex splits whichever pane is in focus.
- Keep `--focus=false`, unless the user asked to be taken there.
- The answer has the new pane's ID in `block_ids`. `rex capture -b <id> --trim` prints what it shows, and
  `rex block close <id>` closes it.
- Close only panes that you opened, and don't type into the user's other panes. They may be working in them.
