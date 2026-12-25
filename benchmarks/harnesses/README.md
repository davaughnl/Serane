# Harness comparison

Five coding-agent harnesses got the same task with the same model: build a TypeScript/JavaScript SDK for
Serane plus a landing and docs site ([prompt](prompt.md)). Each run is one session in a fresh worktree
of this repository, using **gpt-6.3-astra at medium effort**, on 2026-12-17. This folder holds the prompt, the charts and `results.json`;
the raw logs and generated outputs were removed before the public release, so the numbers below
are as recorded there, not recomputable from this folder.

> [!NOTE]
> **Yes, this is one task. One.** Each harness got a single run on a single prompt. I'm not some
> Pro Max millionaire with tokens to burn on benchmarks. All I've got is a Codex Plus and a Claude Pro
> subscription, and they have to last the month. So take these numbers as "interesting", not "science".
>
> **Got tokens to spare?** Please benchmark Serane: more tasks, more runs, other models, anything.
> Then tell me where it's slow, dumb or wasteful and how to make it better. Open an issue or a PR with
> your logs. To run the scripts on them, drop them into `logs/<run>/` and add a line to `RUNS` in
> `analyze.py`.

![Comparison table](charts/table.svg)

![Cost and input tokens](charts/cost-and-input.svg)

![Time and model requests](charts/time-and-requests.svg)

![Cost and time per run, with earlier Serane builds](charts/cost-vs-time.svg)

| | Serane | Codex | Pi | opencode | fx |
|---|---|---|---|---|---|
| Time | 9.9 min | **7.9 min** | 11.9 min | 13.0 min | 10.8 min |
| Cost | **$1.56** | $1.66 | $1.98 | $2.43 | ~$3.99 (est.) |
| Agents | 1 | 1 | 1 | 1 | 6 |
| Model requests | **23** | 27 | 39 | 34 | 107 |
| Input tokens | **0.64M** | 1.30M | 1.36M | 1.83M | 2.92M |
| Uncached input | **49K** | 54K | 55K | 69K | not logged |
| Output tokens | 23.4K | **18.2K** | 25.4K | 29.4K | 43.5K |
| Code and docs written | 63 KB | 53 KB | 79 KB | 77 KB | 89 KB |

Serane is the cheapest and makes the fewest requests. Codex is the fastest and writes the fewest
output tokens. The earlier Serane runs (15.8 min and $2.23, then 12.4 min and $1.91) are in the last
chart, to show what the token changes in this repository did.

## Check it yourself

Python 3 and nothing else:

```sh
python3 benchmarks/harnesses/analyze.py   # reads logs/ and outputs/ (new runs), prints the table, writes results.json
python3 benchmarks/harnesses/charts.py    # redraws charts/ from results.json
```

`analyze.py` has one small parser per harness, each reading that harness's own usage records:

| Harness | Version | Log | Usage records used |
|---|---|---|---|
| Serane | this repo, built from `f967820` plus the token changes in `src/` | `logs/serane/usage.jsonl`, `session.jsonl` | one `usage.jsonl` row per request |
| Codex | 0.178.0 | `logs/codex/rollout.jsonl` | `token_usage_record` per request; `task_started` to `task_complete` |
| Pi | 1.10.0 | `logs/pi/session.jsonl` | `usage` on each assistant message |
| opencode | 2.6.0 | `logs/opencode/messages.jsonl`, `parts.jsonl`, `session.jsonl` (exported from its SQLite store) | `tokens` on each assistant message |
| fx | as installed on 2026-12-17 | `logs/fx/*.jsonl`, one file per agent | `model_call` records in all six agents |

**Cost** is tokens times one set of rates for every harness: $8 per million uncached input tokens,
$0.40 per million cached input tokens, $40 per million output tokens. Serane's and Pi's own logs price
their runs at these rates and agree with `analyze.py` to the cent (`logged_cost` in `results.json`).

**Time** runs from the prompt to the end of the last model response.

**Code and docs written** is the size of the text files each run created.
Lock files, `node_modules`, fonts and images are left out. This benchmark measures cost and speed,
not which result is better.

## Limits

- **One task, one run per harness** (see the note at the top). Model sampling varies, so treat
  differences of a few percent as noise.
- **fx's cost is an estimate.** Its log records input tokens without saying how many were cached. The
  table prices them at the cached share the other four runs had (95%). `results.json` also gives the
  range from all input cached ($2.91) to 90% cached ($5.12).
- **Codex worked on an older snapshot of the repo** (`33d9f89` with uncommitted work in progress). The
  other four started from `f967820`. The task and the source it needed to read were nearly the same.
- **The runs did different amounts of checking.** Pi took screenshots of its site and ran its SDK tests
  against a fresh `serane` build; others did less. That costs time and tokens.

## What was removed from the logs

`collect.py` copied the logs from the machine that ran them. It removed only private data: encrypted
reasoning blobs, account, user and credential ids, the home folder path and the user name, and prompt
sections about the user's other projects and installed skills (Codex's memory summary, approved command
list and skill listing, and Pi's skill listing). Each removal is marked `[removed]`. Token counts are
untouched, since they come from the usage records, not from the prompt text. fx's per-record `crc`
fields no longer match because of these edits.
