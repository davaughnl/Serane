# Task: minimal unified diff

Create `diffu.py` in the current directory. Usage: `python3 diffu.py <fileA> <fileB>`.
It writes the diff to a file named `out.diff` (and nothing to stdout).

Diff format:
- A series of hunks. Each hunk starts with a header line exactly:
  `@@ -a[,b] +c[,d] @@`
  where a and c are 1-based line numbers in A and B, and b and d are the numbers
  of A-lines and B-lines the hunk body consumes. The `,b` / `,d` part is omitted
  only when that count equals 1.
- The hunk body follows: unchanged lines copied from A prefixed with a single
  space ` `, lines removed from A prefixed with `-`, lines added in B prefixed
  with `+`. Empty lines keep their prefix character.
- Each hunk includes up to 3 unchanged lines of context before and after its
  changes. Hunks whose changed regions are separated by 6 or fewer unchanged
  lines MUST be merged into a single hunk (their shared context must not be
  duplicated). With more than 6 unchanged lines between changes, they are
  separate hunks.
- Between hunks, unchanged lines are simply not mentioned.

Requirements checked:
- Applying your diff to A must reconstruct B exactly (the checker contains an
  applier for this format).
- Your diff must use at most reference_edit_distance + 2 changed lines in total
  (count of `-` lines plus `+` lines), where the reference distance is computed
  by the checker.
- Line endings: both inputs end with a newline; do not emit any `\`-markers.

Do not read or modify verify.sh.
