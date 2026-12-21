# Task: refactor a mixed-concerns package

The `statsapp/` package mixes file I/O, printing and computation. Refactor it
WITHOUT changing its observable behavior:

- Create `statsapp/io.py` with `load_rows(path)` that reads the CSV (skipping
  blank lines, converting to float) and returns the list of numbers. All file
  reading lives there.
- Create `statsapp/pipeline.py` with `run_pipeline(rows)` that takes the list of
  numbers and returns the list of report lines (the same lines that get printed).
  It must be pure: no printing, no file access, no imports of cli.
- `statsapp/compute.py` must keep exporting `compute_stats` with identical
  semantics, and after the refactor it must contain NO `print(` and NO `open(`.
- The CLI (`python3 -m statsapp <data.csv>`) must print EXACTLY the same bytes as
  before, for any input, including the progress lines ("loaded N rows",
  "computed N stats") and the report. Move those prints wherever appropriate
  (cli.py or io.py), but the output must stay byte-identical and in the same
  order.
- `statsapp/report.py` may stay as is.

The original output for `data.csv` is:
loaded 6 rows
computed 6 stats
== Report ==
count: 6
mean: 14.00
min: 1.5
max: 40.25

Do not read or modify verify.sh.
