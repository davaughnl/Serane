# Conversations

The terminal CLI saves conversations under `~/.pikachu/sessions` unless you pass `--no-save`. The Node library uses separate live ACP sessions.

## Pick up a task

```bash
pikachu sessions
pikachu -c "Now check the edge cases"
pikachu -r
```

`-c` continues the most recent conversation in this directory. `-r` opens a picker. Use `--session <id>` for a specific conversation. `pikachu sessions --all` lists conversations across projects.

## Explore another approach

```bash
pikachu -c --fork "Try a simpler implementation"
```

`--fork` copies the conversation. Both branches still operate on the same working directory. Use separate Git worktrees if you need independent files.

## Undo changes

Use `/undo` in an interactive session to review and undo tracked changes. `pikachu restore` lists saved workspace states. A snapshot cannot reverse external effects such as network requests or changes to a database.
