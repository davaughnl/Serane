# Task: extract ERROR lines

Create `extract.py` in the current directory that:
1. Reads `server.log` (same directory). Lines look like `YYYY-MM-DD HH:MM:SS LEVEL message`.
2. Writes `errors.txt` (same directory) containing only the lines whose LEVEL is
   ERROR, in their original order, each line unchanged and ending with a newline.
3. Prints the number of ERROR lines to stdout (just the integer).

Do not change server.log. Do not read or modify verify.sh.
