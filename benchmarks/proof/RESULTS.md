# Serane proof — measured results

Measured 2026-12-25T21:54:05Z on Linux x86_64 (kernel 6.1.190+), source commit `4c2618d`, 510 tracked files. Serane build: static, text-only Linux x86-64 release build (SERANE_STATIC=ON, SERANE_PIXEL_UI=OFF), built locally with the release workflow recipe and Zig 0.17.1; not a published asset. Regenerate with `python3 benchmarks/proof/proof.py`; raw timings in `results.json`.

| Binary | Version | On disk | Stripped | gzip-9 | `--version` median | p95 |
|---|---|---:|---:|---:|---:|---:|
| serane | serane 1.0.0 | 5.72 MB (5,721,888 B) | 5.72 MB (5,721,888 B) | 2.72 MB (2,722,049 B) | 0.53 ms | 0.72 ms |
| codex | codex-cli 0.180.0 | 317.41 MB (317,412,152 B) | 317.41 MB (317,412,152 B) | 126.30 MB (126,297,203 B) | 4.46 ms | 4.92 ms |

Not installed on this machine, therefore **not measured**: claude, opencode, pi, fx, gemini, grok. Any numbers for them elsewhere are labeled claims, not measurements from this run.

## Serane fixed token prefix (mock Anthropic capture)

| Mode | System chars | Tools chars | Tools | Prefix est. tokens (chars/4) |
|---|---:|---:|---|---:|
| core | 3,022 | 4,549 | search, read_file, apply_patch, bash, exec, tools | ~1,893 |
| exec | 3,012 | 2,826 | apply_patch, exec, tools | ~1,460 |

## Serane repeat search

Files-mode search (`glob: src/*.cpp`) in this repo, 21 searches in one session via mock tool calls: first 7.66 ms, repeat median **0.78 ms**, repeat min 0.61 ms. response-sent to next-request-arrival on loopback; includes client round-trip processing.
