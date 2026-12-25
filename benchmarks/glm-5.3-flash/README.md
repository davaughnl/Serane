# GLM-5.3-Flash harness benchmark

Seven coding harnesses ran the same 24 tasks with `glm-5.3-flash` via Z.ai Coding Plan, with `max` effort requested: 168 graded runs. Serane was tested on an earlier build, before 1.0.0, and has not been rerun on the current build. This is a separate evaluation from the [existing harness comparison](../harnesses/README.md).

| Harness | Tasks passed | Median time on 16 shared tasks | Estimated cost for 24 attempts | Successful tool calls |
|---|---:|---:|---:|---:|
| Claude Code | **20/24 (83.3%)** | 31.85 s | $0.9805 | 394/439 |
| OpenCode | 19/24 (79.2%) | 33.99 s | $1.0441 | 393/431 |
| Freehand | 19/24 (79.2%) | 38.69 s | $0.6722 | **249/249** |
| Serane | 18/24 (75.0%) | 32.07 s | **$0.5584** | 278/298 |
| Oh My Pi | 18/24 (75.0%) | **25.59 s** | $0.7031 | 293/312 |
| Pi + OPPi | 18/24 (75.0%) | 43.44 s | $0.6752 | 282/297 |
| Codex | 16/24 (66.7%) | 46.34 s | $0.7180 | 283/321 |

## Charts and data

- Rankings: [success](charts/success-ranking.png), [time](charts/time-ranking.png), [cost](charts/cost-ranking.png), [combined efficiency](charts/efficiency-ranking.png).
- Comparisons: [success vs. time](charts/success-vs-time.png), [success vs. cost](charts/success-vs-cost.png), [tool-call success vs. cost](charts/tool-success-vs-cost.png).
- Data: [per-run CSV](runs.csv) and [full metrics JSON](summary.json). The JSON also includes paired timing summaries for four harnesses from an earlier round; only the final 168 runs feed these charts.

To regenerate the seven charts from the recorded results, install Python 3 and `rsvg-convert`, then run `python3 benchmarks/glm-5.3-flash/charts.py` from the repository root. Rendering does not make model requests or run verifiers.

## Task sources

| Source | Count | Tasks or revision |
|---|---:|---|
| [Local starter](tasks/) | 8 | Prompts, starter fixtures, and verifiers included |
| [Local hard](tasks-hard/) | 8 | Prompts, starter fixtures, and verifiers included |
| [Terminal-Bench 4.1](https://github.com/harbor-framework/terminal-bench/tree/4070d6cef56a7d20cb5dc98d5e10ada88a6b9440/tasks) | 4 | `ontology-kg-querying`, `session-window-debug`, `sound-change-cascade`, `wal-recovery-ordering` |
| [Terminal-Bench 2.1](https://github.com/harbor-framework/terminal-bench-2-1/tree/12b7565679ce5006230b820666353673a133db93/tasks) | 2 | `cancel-async-tasks`, `constraints-scheduling` |
| [DeepSWE 1.1](https://github.com/datacurve-ai/deep-swe/tree/0b9fabbb63b9104d678fe965e1632f2dd9eaa2ea/tasks) | 2 | `cattrs-partial-structuring-recovery`, `tomlkit-toml-table-converters` |

The Terminal-Bench 2.1 and DeepSWE 1.1 samples were drawn from suites used by [Harness Hub](https://huggingface.co/spaces/harness-hub/harness-leaderboard). The public tasks used local environment adaptations and a 20-minute agent limit, except `cancel-async-tasks`, which had 15 minutes. These are not official leaderboard scores. Upstream task content is linked, not vendored. This directory publishes the results, local task materials and chart renderer, not the machine-specific execution stack, credentials or raw sessions.

## How to read the results

- **Success:** The verifier determines whether each submitted result passes. A patch left at timeout counts as a pass if it passes verification.
- **Time:** Includes harness execution and its tools, but not the separately timed verifier. The chart compares the same 16 tasks that all seven harnesses finished and passed within the deadline. It does not measure typical time across all 24 attempts.
- **Cost:** Estimated from recorded tokens using reference rates of $0.15 per million uncached input tokens, $0.03 per million cached input tokens and $0.50 per million output tokens. These are not Coding Plan charges. One Pi run had no token telemetry, so its reported cost is incomplete.
- **Tool calls:** Each harness has its own tools and reports success in its native event format. Both the counts and percentages matter; tool calls are not equivalent units of work across harnesses.
- **Efficiency:** Pass rate (0–1) divided by the product of median time on the shared tasks and estimated cost across all attempts. This is a descriptive score, not a standardized metric.
- **Execution:** One run at a time, with the harness, tools and verifier in the same cgroup: 4 GiB RAM, no swap, affinity to two logical CPUs, and a 125% total CPU quota. Inference and existing provider proxies were outside the cgroup. The harnesses were not all run at the same time: four were repeated first, then Claude Code, Serane and Oh My Pi were added. The results describe this sample, not a general ranking.
