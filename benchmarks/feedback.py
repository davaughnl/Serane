"""Paired live-model feedback evaluation. Planning is free; --execute sends requests."""
import argparse
import json
import os
import pathlib
import random
import shutil
import subprocess
import tempfile
import time


def plan(manifest, runs, seed):
    rng = random.Random(seed)
    jobs = []
    for task in manifest:
        if not task.get("id") or not isinstance(task.get("files"), dict) or not task.get("verify"):
            raise ValueError("Every task needs id, files, prompt, and verify argv lists")
        for name in task["files"]:
            path = pathlib.PurePosixPath(name)
            if path.is_absolute() or ".." in path.parts or not path.parts:
                raise ValueError(f"Unsafe fixture path: {name}")
        if not isinstance(task.get("prompt"), str) or not all(
                isinstance(cmd, list) and cmd and all(isinstance(arg, str) for arg in cmd) for cmd in task["verify"]):
            raise ValueError("prompt must be text; verify must contain nonempty argv lists")
        for repeat in range(runs):
            modes = [True, False]
            rng.shuffle(modes)
            jobs += [(task, repeat, mode) for mode in modes]
    return jobs


def evaluate(args, task, repeat, feedback):
    with tempfile.TemporaryDirectory(prefix="gx_feedback_bench_") as folder:
        root = pathlib.Path(folder)
        workspace = root / "workspace"
        workspace.mkdir()
        for name, content in task["files"].items():
            target = workspace / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(content)
        usage = root / "usage.jsonl"
        env = {**os.environ, "PIKACHU_USAGE_LOG": str(usage), "PIKACHU_CACHE_WARMING": "off"}
        command = [args.pikachu, "-y", "--no-save", "--no-undo", "--no-mcp", "--no-instructions",
                   "--max-turns", str(args.max_turns), "-p", args.provider]
        if args.model:
            command += ["-m", args.model]
        if not feedback:
            command += ["--no-feedback"]
        started = time.monotonic()
        timed_out = False
        with (root / "agent.log").open("w+") as log:
            try:
                proc = subprocess.run(command + [task["prompt"]], cwd=workspace, env=env,
                                      stdout=log, stderr=subprocess.STDOUT, timeout=args.timeout)
                code = proc.returncode
            except subprocess.TimeoutExpired:
                timed_out, code = True, 124
            elapsed = time.monotonic() - started
        checks = []
        for argv in task["verify"]:
            try:
                proc = subprocess.run(argv, cwd=workspace, capture_output=True, timeout=30)
                checks.append(proc.returncode == 0)
            except subprocess.TimeoutExpired:
                checks.append(False)
        rows = [json.loads(line) for line in usage.read_text().splitlines()] if usage.exists() else []
        totals = {key: sum(row.get(key, 0) for row in rows) for key in ("input", "output", "reasoning", "cache_read", "cache_write")}
        return {"task": task["id"], "repeat": repeat, "feedback": feedback, "provider": args.provider,
                "model": args.model, "exit_code": code, "timed_out": timed_out,
                "success": code == 0 and all(checks), "checks": checks, "seconds": elapsed,
                "requests": len(rows),
                "request_bytes": sum(r.get("request_bytes", 0) for r in rows),
                "parallel_reads": max((r.get("parallel_reads", 0) for r in rows), default=0),
                "tool_ms": max((r.get("tool_ms", 0) for r in rows), default=0),
                **{key: [r[key] for r in rows if key in r]
                   for key in ("first_delta_ms", "first_text_ms", "first_tool_ms")},
                "tool_calls": max((r.get("tool_executions", 0) for r in rows), default=0),
                "tool_attempts": max((r.get("tool_attempts", 0) for r in rows), default=0), **totals,
                "feedback_ms": max((r.get("feedback_ms", 0) for r in rows), default=0),
                "feedback_checks": max((r.get("feedback_checks", 0) for r in rows), default=0)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=pathlib.Path)
    parser.add_argument("--execute", action="store_true", help="send live model requests and execute fixture verifiers")
    parser.add_argument("--pikachu", default=shutil.which("pikachu"))
    parser.add_argument("--provider")
    parser.add_argument("--model")
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--max-turns", type=int, default=12)
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--output", type=pathlib.Path, default=pathlib.Path("feedback-results.jsonl"))
    args = parser.parse_args()
    if args.runs < 1 or args.max_turns < 1 or args.timeout < 1:
        parser.error("runs, max-turns, and timeout must be positive")
    manifest = json.loads(args.manifest.read_text())
    jobs = plan(manifest, args.runs, args.seed)
    print(json.dumps({"runs": len(jobs), "max_loop_requests": len(jobs) * args.max_turns,
                      "execute": args.execute, "tasks": [task["id"] for task in manifest]}), flush=True)
    if not args.execute:
        return
    if not args.pikachu or not args.provider:
        parser.error("--execute requires --pikachu and --provider")
    args.pikachu = str(pathlib.Path(args.pikachu).resolve())
    # Exclusive creation prevents an accidental rerun from overwriting earlier measurements.
    with args.output.open("x") as output:
        for task, repeat, feedback in jobs:
            result = evaluate(args, task, repeat, feedback)
            output.write(json.dumps(result) + "\n")
            output.flush()
            print(json.dumps(result), flush=True)


if __name__ == "__main__":
    main()
