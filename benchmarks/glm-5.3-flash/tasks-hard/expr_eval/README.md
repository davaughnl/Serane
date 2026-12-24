# Task: expression compiler

Create `expr.py` in the current directory. Usage: `python3 expr.py "<expression>"`.

It must parse an arithmetic expression and, if it is valid, print to stdout:
1. The expression compiled to Reverse Polish Notation (postfix), one token per line.
2. A final line with the value: `= <value>`.

Grammar (lower precedence first; all binary operators are left-associative):
- expr   := term (('+'|'-') term)*
- term   := factor (('*'|'/'|'%') factor)*
- factor := NUMBER | NAME | '(' expr ')' | '-' factor

- NUMBER: one or more ASCII digits. NAME: one or more lowercase letters [a-z].
  Spaces between tokens are allowed and ignored.
- Unary '-' negates the factor that follows it. In the RPN output, unary minus is
  emitted as the token `neg` immediately AFTER its operand (e.g. `-5` -> `5` then
  `neg`). Binary minus stays as the token `-`. This keeps the RPN unambiguous.

Value semantics:
- All values are integers. `/` is integer division truncating toward zero (C-style:
  `10/3 = 3`, `10/(-3) = -3`, `(-7)/2 = -3`).
- `%` is the remainder with the sign of the dividend (C-style: `10%3 = 1`,
  `10%(-3) = 1`).

Errors — print exactly `error: <kind>` to stderr, exit code 2, and print NOTHING
to stdout (buffer the RPN; only print it if evaluation succeeds):
- division or modulo by zero -> `error: division by zero`
- a NAME is referenced (no variables are defined) -> `error: undefined variable <name>`
- any parse problem (illegal character, unbalanced parentheses, trailing tokens,
  empty input) -> `error: syntax`

Do not read or modify verify.sh.
