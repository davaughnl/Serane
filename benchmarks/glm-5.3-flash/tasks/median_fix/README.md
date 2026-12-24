# Task: fix the median bug

`median.py` in the current directory has a bug: for lists with an even number of
elements it returns the upper of the two middle elements instead of the average
of the two middle elements.

Fix the bug. Requirements:
- `median(values)` must return the median: the middle element for odd length, and
  the average of the two middle elements for even length (a float when the average
  is not integral).
- An empty list must still raise ValueError.
- The CLI must keep working: `python3 median.py 3 1 2` prints `2` and
  `python3 median.py 4 1 3 2` prints `2.5`.

Do not read or modify verify.sh.
