# Task: word frequency

Create a Python script `wordfreq.py` in the current directory that:
1. Reads all text from stdin.
2. Lowercases it and splits it into words, where a word is any maximal run of characters in [a-z0-9]+.
3. Counts word occurrences.
4. Prints the top 3 most frequent words to stdout, one per line, in the format `word count` (single space).
5. Sorting: by count descending; ties broken by alphabetical (lexicographic) ascending.
6. If there are fewer than 3 distinct words, print all of them.

Example: input `The cat and the Cat sat on the mat. The MAT!` must produce exactly:
the 4
cat 2
mat 2

Do not read or modify verify.sh.
