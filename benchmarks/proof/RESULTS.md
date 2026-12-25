# Serane proof — measured results

Measured 2026-12-25T02:05:46Z on Linux x86_64 (kernel 7.0.0-58-generic), repo commit `d1152d4ce44c`, 624 tracked files. Serane build config: {'CMAKE_BUILD_TYPE': 'Release', 'SERANE_EXEC': 'ON', 'SERANE_PIXEL_UI': 'ON', 'SERANE_STATIC': 'OFF'}. Regenerate with `python3 benchmarks/proof/proof.py`; raw timings in `results.json`.

| Binary | Version | On disk | Stripped | gzip-9 | `--version` median | p95 |
|---|---|---:|---:|---:|---:|---:|
| serane | serane 1.0.0 | 3.52 MB (3,524,976 B) | 2.79 MB (2,788,384 B) | 1.37 MB (1,371,678 B) | 11.27 ms | 43.14 ms |
| codex | codex-cli 0.164.0-alpha.9 | 306.51 MB (306,508,968 B) | 306.51 MB (306,508,968 B) | 113.41 MB (113,413,981 B) | 13.25 ms | 44.59 ms |

Not installed on this machine, therefore **not measured**: claude, opencode, pi, fx, gemini, grok. Any numbers for them elsewhere are labeled claims, not measurements from this run.

## Serane fixed token prefix (mock Anthropic capture)

| Mode | System chars | Tools chars | Tools | Prefix est. tokens (chars/4) |
|---|---:|---:|---|---:|
| core | 3,054 | 4,549 | search, read_file, apply_patch, bash, exec, tools | ~1,901 |
| exec | 3,044 | 2,826 | apply_patch, exec, tools | ~1,468 |

## Serane repeat search

Files-mode search (`glob: src/*.cpp`) in this repo, 21 searches in one session via mock tool calls: first 59.19 ms, repeat median **1.52 ms**, repeat min 1.39 ms. response-sent to next-request-arrival on loopback; includes client round-trip processing.
