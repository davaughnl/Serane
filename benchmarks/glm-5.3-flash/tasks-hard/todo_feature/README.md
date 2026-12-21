# Task: add priorities to a todo CLI (backward compatible)

`todo.py` and `storage.py` implement a tiny todo CLI backed by `todo.json`
(entries: id, title, done). Add priorities WITHOUT breaking old data files:

- Priorities are integers 1..3 (1 = highest). Every entry may carry a
  "priority" field; when loading a file whose entries lack it, they are treated
  as priority 2.
- `add` gains an optional flag AFTER the title: `todo.py add "TITLE" [--priority N]`.
  Without the flag the priority is 2. With an invalid N (not 1, 2 or 3): print
  exactly `error: priority must be 1, 2 or 3` to stderr, exit code 2, and leave
  todo.json untouched.
- After `add` or `done`, the saved todo.json must contain an explicit integer
  "priority" for EVERY entry (old entries included). Read-only commands (`list`,
  `top`) must never modify todo.json.
- `list` output changes to, for every entry, one line:
  `<id> [<x or space>] <title> (p<PRIORITY>)`
  sorted by priority ascending, ties by id ascending.
- New command `top N`: prints at most N entries that are NOT done, same ordering
  and same line format. `top 0` prints nothing and exits 0. If N is not a
  non-negative integer, print exactly `error: bad count` to stderr, exit 2.
- `done <id>` behaves as before (no output), but saves with priorities.

Do not read or modify verify.sh.
