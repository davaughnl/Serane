#!/usr/bin/env python3
"""Recompute every number in README.md from logs/ and outputs/, then write results.json.

Standard library only. Each harness logs usage in its own format; one parser per harness turns its
log into the same totals. Cost is tokens times the rates below.
"""
import json
from datetime import datetime
from pathlib import Path

HERE = Path(__file__).resolve().parent
LOGS = HERE / "logs"

# USD per million tokens for gpt-6.3-astra. Pikachu's and Pi's own cost logs use these same rates.
RATES = {"uncached": 8.00, "cached": 0.40, "output": 40.00}

RUNS = [  # (id, label, harness, parser)
    ("codex", "Codex", "codex", "codex"),
    ("pikachu", "Pikachu", "pikachu", "pikachu"),
    ("pikachu-run1", "Pikachu, run 1", "pikachu", "pikachu"),
    ("pikachu-run2", "Pikachu, run 2", "pikachu", "pikachu"),
    ("pi", "Pi", "pi", "pi"),
    ("opencode", "opencode", "opencode", "opencode"),
    ("fx", "fx", "fx", "fx"),
]


def jsonl(path):
    return [json.loads(line) for line in open(path) if line.strip()]


def iso_ms(s):
    return datetime.fromisoformat(s.replace("Z", "+00:00")).timestamp() * 1000


def req(uncached, cached, output, reasoning=0):
    return {"uncached": uncached, "cached": cached, "output": output, "reasoning": reasoning}


def codex(d):
    recs = jsonl(d / "rollout.jsonl")
    reqs, start, end = [], None, None
    for r in recs:
        p = r.get("payload", {})
        if r["type"] == "token_usage_record":
            u = p["usage"]
            reqs.append(req(u["input_tokens"] - u["cached_input_tokens"], u["cached_input_tokens"],
                            u["output_tokens"], u["reasoning_output_tokens"]))
        elif p.get("type") == "task_started":
            start = iso_ms(r["timestamp"])
        elif p.get("type") == "task_complete":
            end = iso_ms(r["timestamp"])
    return {"agents": {"main": reqs}, "wall_ms": end - start}


def pikachu(d):
    rows = jsonl(d / "usage.jsonl")
    reqs = [req(r["input"], r["cache_read"], r["output"], r.get("reasoning", 0)) for r in rows]
    # Each row is written when its request ends; "time" is in seconds.
    start = rows[0]["time"] * 1000 - rows[0]["elapsed_ms"]
    return {"agents": {"main": reqs}, "wall_ms": rows[-1]["time"] * 1000 - start,
            "logged_cost": sum(r["cost_usd"] for r in rows)}


def pi(d):
    recs = jsonl(d / "session.jsonl")
    msgs = [r for r in recs if r.get("type") == "message"]
    start = next(iso_ms(r["timestamp"]) for r in msgs if r["message"]["role"] == "user")
    done = [r for r in msgs if r["message"]["role"] == "assistant"]
    reqs = [req(m["usage"]["input"], m["usage"]["cacheRead"], m["usage"]["output"], m["usage"]["reasoning"])
            for m in (r["message"] for r in done)]
    return {"agents": {"main": reqs}, "wall_ms": iso_ms(done[-1]["timestamp"]) - start,
            "logged_cost": sum(r["message"]["usage"]["cost"]["total"] for r in done)}


def opencode(d):
    msgs = jsonl(d / "messages.jsonl")
    start = next(m["data"]["time"]["created"] for m in msgs if m["type"] == "user")
    done = [m["data"] for m in msgs if m["type"] == "assistant"]
    reqs = [req(t["input"], t["cache"]["read"], t["output"], t["reasoning"]) for t in (m["tokens"] for m in done)]
    return {"agents": {"main": reqs}, "wall_ms": max(m["time"]["completed"] for m in done) - start}


def fx(d):
    """fx logs input tokens without a cached/uncached split, so its cost is an estimate (see estimate_fx)."""
    agents, start, end, roles = {}, None, 0, {}
    for path in sorted(d.glob("*.jsonl")):
        recs = jsonl(path)
        sid = next(r["id"] for r in recs if r["kind"] == "session_created")
        reqs = []
        for r in recs:
            if r["kind"] == "child_spawned":
                roles[r["child"]] = r["data"]["agent"]
            elif r["kind"] == "input_accepted" and start is None:
                start = r["ts"]
            elif r.get("type") == "model_call" and r["data"].get("outcome") == "completed":
                reqs.append(req(r["data"]["input_tokens"], 0, r["data"]["output_tokens"]))
                end = max(end, r["data"]["at_ms"])  # at_ms is when the call finished
        agents[sid] = reqs
    named = {f"{roles.get(sid, 'root')} {sid}": reqs for sid, reqs in agents.items()}  # names repeat
    return {"agents": named, "wall_ms": end - start, "cache_unknown": True}


def total(agents, key):
    return sum(r[key] for reqs in agents.values() for r in reqs)


def cost(uncached, cached, output):
    return (uncached * RATES["uncached"] + cached * RATES["cached"] + output * RATES["output"]) / 1e6


def output_bytes(run):
    folder = HERE / "outputs" / run
    return sum(p.stat().st_size for p in folder.rglob("*") if p.is_file()) if folder.exists() else None


def summarize(run, label, harness, data):
    a = data["agents"]
    inp = total(a, "uncached") + total(a, "cached")
    out = {
        "id": run, "label": label, "harness": harness,
        "minutes": round(data["wall_ms"] / 60000, 2),
        "agents": len(a),
        "requests": sum(len(r) for r in a.values()),
        "input": inp, "uncached": total(a, "uncached"), "cached": total(a, "cached"),
        "output": total(a, "output"), "reasoning": total(a, "reasoning"),
        "max_context": max(r["uncached"] + r["cached"] for reqs in a.values() for r in reqs),
        "output_bytes": output_bytes(run),
        "per_agent": {k: {"requests": len(v), "input": sum(r["uncached"] + r["cached"] for r in v),
                          "output": sum(r["output"] for r in v)} for k, v in a.items()} if len(a) > 1 else None,
    }
    if data.get("cache_unknown"):
        out["cost"] = None
    else:
        out["cost"] = round(cost(out["uncached"], out["cached"], out["output"]), 4)
        out["cached_share"] = out["cached"] / inp
    if "logged_cost" in data:
        out["logged_cost"] = round(data["logged_cost"], 4)
    return out


def estimate_fx(results):
    """Price fx's input at the cached share the other measured runs had, and give the full range too."""
    known = [r["cached_share"] for r in results if r.get("cached_share") is not None and r["id"] in MAIN]
    share = sum(known) / len(known)
    for r in results:
        if r["cost"] is None:
            r["cached_share_assumed"] = round(share, 4)
            r["cost"] = round(cost(r["input"] * (1 - share), r["input"] * share, r["output"]), 4)
            r["cost_range"] = [round(cost(0, r["input"], r["output"]), 4),
                               round(cost(r["input"] * 0.1, r["input"] * 0.9, r["output"]), 4)]
            r["cost_estimated"] = True


MAIN = ["codex", "pikachu", "pi", "opencode", "fx"]


def table(results):
    rows = [r for r in results if r["id"] in MAIN]
    head = "| | " + " | ".join(r["label"] for r in rows) + " |\n|---|" + "---|" * len(rows)
    line = lambda name, f: f"| {name} | " + " | ".join(f(r) for r in rows) + " |"
    return "\n".join([
        head,
        line("Time", lambda r: f"{r['minutes']:.1f} min"),
        line("Cost", lambda r: ("~" if r.get("cost_estimated") else "") + f"${r['cost']:.2f}"),
        line("Agents", lambda r: str(r["agents"])),
        line("Model requests", lambda r: str(r["requests"])),
        line("Input tokens", lambda r: f"{r['input'] / 1e6:.2f}M"),
        line("Uncached input", lambda r: "not logged" if r.get("cost_estimated") else f"{r['uncached'] / 1e3:.0f}K"),
        line("Output tokens", lambda r: f"{r['output'] / 1e3:.1f}K"),
        line("Output written", lambda r: f"{r['output_bytes'] / 1e3:.0f} KB"),
    ])


def main():
    parsers = {"codex": codex, "pikachu": pikachu, "pi": pi, "opencode": opencode, "fx": fx}
    results = [summarize(run, label, harness, parsers[p](LOGS / run)) for run, label, harness, p in RUNS]
    estimate_fx(results)
    (HERE / "results.json").write_text(json.dumps({"rates_per_million": RATES, "runs": results}, indent=2) + "\n")
    print(table(results))


if __name__ == "__main__":
    main()
