# Task: markdown tables to JSON

Create `mdtable.py` in the current directory. Usage: `python3 mdtable.py tables.md`.
It must write `tables.json`: a JSON array (indent=2) with one object per table in
the file, in order. Each table object has exactly these keys in this order:
"headers", "align", "rows".

Parsing rules:
- A table starts at a line whose first non-space character is `|`. The NEXT line
  must be its alignment row (you can assume every table in the file is valid).
  The table continues with body rows until a blank line, a line whose first
  non-space character is not `|`, or the end of the file.
- Row parsing: strip the line; it starts with `|` and ends with `|`. Remove those
  two outer pipes, then split the remainder on UNESCAPED pipes: a backslash
  escapes the character right after it (so `\|` does not split). Each cell is
  then trimmed of surrounding spaces, and finally every `\|` inside a cell is
  replaced by `|`. Backslash before any other character is kept as-is.
- The alignment row maps to "align" per column: a cell of only dashes, colons and
  spaces after trimming: starts with ':' and ends with ':' -> "center";
  starts with ':' -> "left"; ends with ':' -> "right"; otherwise -> null.
- Body rows: shorter rows than the header are padded with "" at the end.
- Lines outside tables (headings, blank lines) are ignored.
- Do not modify tables.md.

Do not read or modify verify.sh.
