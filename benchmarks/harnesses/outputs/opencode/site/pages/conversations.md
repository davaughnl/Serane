# Conversations

The terminal CLI saves conversations under `~/.serane/sessions` unless you pass `--no-save`. The Node library uses separate live ACP sessions.

## Pick up a task

```bash
serane sessions
serane -c "Now check the edge cases"
serane -r
```

`-c` continues the most recent conversation in this directory. `-r` opens a picker. Use `--session <id>` for a specific conversation. `serane sessions --all` lists conversations across projects.

## Explore another approach

```bash
serane -c --fork "Try a simpler implementation"
```

`--fork` copies the conversation. Both branches still operate on the same working directory. Use separate Git worktrees if you need independent files.

## Undo changes

Use `/undo` in an interactive session to review and undo tracked changes. `serane restore` lists saved workspace states. A snapshot cannot reverse external effects such as network requests or changes to a database.
