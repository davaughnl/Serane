# SERANE proof package

Reproducible measurements that need **no model API keys and no external
network**. Everything here is measured on the machine that ran the script;
competitors that are not installed are reported as not measured, never
estimated.

## Run it

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
python3 benchmarks/proof/proof.py            # --runs 100 by default
```

Outputs, written next to the script:

- `RESULTS.md` — the table, with platform, date, versions, and failures
- `results.json` — raw timings and every measured value

## Methodology

- **Binary size.** On-disk bytes of the binary as found; stripped size from
  `strip` on a copy (originals are never modified); gzip-9 of the stripped
  copy, `mtime=0`. SERANE's build here is the Linux x86-64 Release build in
  `build/` — dynamically linked, text UI unless pixel deps were present at
  configure time. Packaged macOS/static figures are different builds and are
  labeled separately wherever they appear.
- **Startup.** `--version`, 100 runs per binary, interleaved with alternating
  order, one warm-up run discarded. Median and p95 reported; raw timings in
  `results.json`. This VM is noisy — medians are the useful figure, tails
  spike under contention. `--version` is process startup, not ready-to-type.
- **Token prefix.** SERANE is pointed at a loopback mock Anthropic endpoint
  (`ANTHROPIC_BASE_URL`, placeholder key, zero external requests) and the
  real first request body is captured: system-prompt chars + tool-definition
  JSON chars, divided by 4. That is an **estimate**, not a tokenizer count.
  Measured in default `core` mode and `--tools exec` mode, with
  `--no-mcp --no-instructions` so the figure is the fixed prefix only.
  Competitor prefixes are not measured here (no equivalent mock route was
  used); competitor token claims elsewhere are labeled claims.
- **Repeat search.** The mock endpoint answers with real `search` tool calls
  (`mode: files`, `glob: src/*.cpp`) in one session in this repository.
  Latency is response-sent → next-request-arrival on loopback, so it
  includes client round-trip processing. First search (cold snapshot) is
  reported separately from the repeat median.

## Claims vs measured

Published competitor figures (for example the original product's site claims
of a 1.2 MB binary and ~1.9k-token overhead, and the Apple Silicon tables in
`../launch-numbers.md`) are **claims or measurements from other machines**,
labeled as such. This package only asserts what `proof.py` measured in the
run recorded in `RESULTS.md`, failures included.

## What this does not prove

Task quality, wall-clock per task, and cost per task need model access and a
separate harness benchmark (see `../README.md` and the feedback eval). This
package covers size, startup, fixed token overhead, and search latency —
the numbers that can be reproduced by anyone, for free, in minutes.
