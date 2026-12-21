# Task: extract and dedupe e-mail addresses

Create `emails.py` in the current directory that:
1. Reads `input.txt` (same directory).
2. Finds all e-mail addresses matching the regex [A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}
3. Lowercases every address, removes duplicates, and sorts them alphabetically.
4. Writes them to `emails.txt`, one per line, each line ending with a newline.
5. Prints the number of unique addresses to stdout (just the integer).

Do not change input.txt. Do not read or modify verify.sh.
