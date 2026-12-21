# Task: spreadsheet formula evaluator

Read `sheet.json` (same directory): an object mapping cell names to either a
JSON number or a formula string starting with `=`. Compute every cell and write
`resolved.json` (same directory, indent=2): same keys, where formula entries are
replaced by their computed value (a JSON number) or an error string.

Formula language (after the `=`):
- expr   := term (('+'|'-') term)*
- term   := factor (('*'|'/') factor)*
- factor := INT | CELL | SUM '(' range ')' | '(' expr ')' | '-' factor
- INT: digits. CELL: one uppercase letter A-Z followed by digits, e.g. B12.
- range: CELL ':' CELL defining a rectangular block; SUM adds its cells in
  row-major order (row by row, columns left to right).
- All arithmetic is on integers; `/` truncates toward zero (C-style).

Error rules (exact):
- A reference to a cell that does not exist in the sheet -> the error `#REF`.
- Division by zero -> `#DIV0`.
- Circular dependencies: every cell that participates in a cycle gets `#CYCLE`,
  and every cell that (transitively) depends on a cycle-affected cell also gets
  `#CYCLE`.
- Error propagation: if any cell referenced anywhere in a formula (in
  left-to-right order of appearance; for ranges, row-major) has an error value,
  the formula evaluates to the FIRST such error (this happens before any
  arithmetic). Cells that depend on an errored cell inherit its error the same
  way.
- Non-formula number cells are copied as-is.

Do not modify sheet.json. Do not read or modify verify.sh.
