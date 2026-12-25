# Benchmarks

- [Harness comparison](harnesses/README.md): Serane, Codex, Pi, opencode and fx on the same task and model, with charts and recorded results.
- [GLM-5.3-Flash harness benchmark](glm-5.3-flash/README.md): 24 tasks each across seven harnesses, with per-run results and charts for success rate, time, cost, and tool calls.
- [Launch numbers](launch-numbers.md): binary size, memory and startup time.
- [Proof package](proof/README.md): reproducible size, startup, token-prefix and search measurements; no model keys needed, raw timings included.
- Feedback evaluation, below.

## Feedback evaluation

`feedback.py` runs paired fresh workspaces with feedback on and off, alternating their order using a fixed seed.
Fixtures and independent verifier commands are in a JSON manifest. The included three tasks are smoke examples;
use 10–20 representative tasks and several repetitions to assess repair quality.

Inspect the plan without making requests or running verifiers:

```sh
python3 benchmarks/feedback.py benchmarks/feedback-tasks.json --runs 3
```

After choosing the provider, model, task set, and spending limit, execute it explicitly:

```sh
python3 benchmarks/feedback.py benchmarks/feedback-tasks.json --runs 3 \
  --serane /absolute/path/to/serane --provider openai --model MODEL --execute \
  --max-turns 12 --timeout 180 --output feedback-results.jsonl
```

Each row records independently checked success, elapsed time, requests, tool calls, input/output/cache tokens,
total request bytes, worker read counts, cumulative tool and feedback time, and checker counts.
The `first_delta_ms`, `first_text_ms` and `first_tool_ms` arrays contain per-attempt callback timings
for attempts that produced those events. They exclude terminal rendering time. Compare paired success and elapsed time before interpreting
token savings. Retries can exceed the model-loop request limit; that limit is not a monetary spending cap.
Configure any financial cap with your provider. Prices are not guessed; compute cost from your account's rates.

Execution runs generated code and the manifest's verifier commands locally. Use disposable fixtures you trust;
the workspace copies isolate files, but they are not an operating-system sandbox. Runs inherit provider sign-in
and use the harness's normal key filtering for commands. No live benchmark is part of the automated test suite.
