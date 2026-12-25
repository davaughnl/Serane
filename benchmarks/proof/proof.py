#!/usr/bin/env python3
"""Reproducible Serane proof measurements. No model keys, no external network.

Measures, on this machine only:
  * stripped binary size + gzip-9 size (Serane and any installed harness found)
  * --version startup, interleaved, median/p95/min, raw timings kept
  * Serane fixed token prefix via a loopback mock Anthropic endpoint
    (core and --tools exec); chars/4 estimate, labeled as an estimate
  * Serane repeat files-mode search latency, driven through the mock endpoint
    as real tool calls in one session (first call reported separately)

Competitors that are not installed are reported as not measured. Nothing here
invents a competitor number; published claims belong in README.md, labeled.

Usage: python3 benchmarks/proof/proof.py [--serane build/serane] [--runs 100]
Writes benchmarks/proof/results.json and RESULTS.md next to this script.
"""
import argparse, gzip, hashlib, io, json, os, platform, shutil, statistics
import subprocess, sys, tempfile, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
HARNESSES = ["codex", "claude", "opencode", "pi", "fx", "gemini", "grok"]


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=120, **kw)


def gzip9_size(path):
    n = 0
    with open(path, "rb") as f, gzip.GzipFile(filename="", mode="wb",
                                                compresslevel=9, mtime=0,
                                                fileobj=_Sink()) as gz:
        sink = gz.fileobj
        while chunk := f.read(1 << 20):
            gz.write(chunk)
        gz.close()
        n = sink.n
    return n


class _Sink(io.RawIOBase):
    def __init__(self): self.n = 0
    def write(self, b): self.n += len(b); return len(b)


def stripped_size(path, tmp):
    """Size after `strip` on a copy; originals are never modified."""
    copy = Path(tmp) / ("stripped-" + Path(path).name)
    shutil.copy2(path, copy)
    r = run(["strip", str(copy)])
    if r.returncode != 0:
        return None, None, f"strip failed: {r.stderr.strip()}"
    return copy.stat().st_size, gzip9_size(copy), None


def version_of(path):
    try:
        r = run([str(path), "--version"])
        return (r.stdout or r.stderr).strip().splitlines()[0]
    except Exception as e:  # recorded, not hidden
        return f"unavailable ({e})"


def startup(paths, runs):
    """Interleaved --version timings; order alternates each round."""
    raw = {name: [] for name in paths}
    failures = []
    for name, p in paths.items():  # warm-up, discarded
        run([str(p), "--version"])
    for i in range(runs):
        order = list(paths.items())
        if i % 2:
            order.reverse()
        for name, p in order:
            t0 = time.perf_counter()
            r = run([str(p), "--version"])
            raw[name].append((time.perf_counter() - t0) * 1000)
            if r.returncode != 0:
                failures.append(f"{name} --version exit {r.returncode}")
    out = {}
    for name, xs in raw.items():
        s = sorted(xs)
        out[name] = {
            "runs": len(xs), "median_ms": statistics.median(xs),
            "p95_ms": s[min(len(s) - 1, int(0.95 * len(s)))],
            "min_ms": s[0], "raw_ms": [round(x, 3) for x in xs],
        }
    return out, failures


class Mock:
    """Loopback Anthropic Messages mock. Records every request body + timing.

    mode="text": always reply with final text (prefix capture).
    mode="search": reply with a search tool call until `searches` tool
    results have come back, then final text. The gap between a response
    being sent and the next request arriving is the tool execution time
    plus client round-trip processing on loopback.
    """

    def __init__(self, mode, searches=0):
        self.mode, self.searches = mode, searches
        self.requests = []  # (arrival_perf, sent_perf, body)
        outer = self

        class H(BaseHTTPRequestHandler):
            def log_message(self, *a): pass

            def do_POST(self):
                arrival = time.perf_counter()
                body = json.loads(self.rfile.read(
                    int(self.headers["content-length"])))
                results = [m for m in body.get("messages", [])
                           if m.get("role") == "user" and isinstance(
                               m.get("content"), list) and any(
                               b.get("type") == "tool_result"
                               for b in m["content"])]
                def sse(ev, data):
                    return (f"event: {ev}\ndata: {json.dumps(data)}\n\n"
                            .encode())
                out = sse("message_start", {"type": "message_start",
                          "message": {"usage": {"input_tokens": 10}}})
                if outer.mode == "search" and len(results) < outer.searches:
                    inp = {"mode": "files", "glob": "src/*.cpp"}
                    out += sse("content_block_start", {
                        "type": "content_block_start", "index": 0,
                        "content_block": {"type": "tool_use",
                                          "id": f"t{len(results)}",
                                          "name": "search", "input": {}}})
                    out += sse("content_block_delta", {
                        "type": "content_block_delta", "index": 0,
                        "delta": {"type": "input_json_delta",
                                  "partial_json": json.dumps(inp)}})
                    out += sse("content_block_stop",
                               {"type": "content_block_stop", "index": 0})
                    stop = "tool_use"
                else:
                    out += sse("content_block_start", {
                        "type": "content_block_start", "index": 0,
                        "content_block": {"type": "text", "text": ""}})
                    out += sse("content_block_delta", {
                        "type": "content_block_delta", "index": 0,
                        "delta": {"type": "text_delta", "text": "done"}})
                    out += sse("content_block_stop",
                               {"type": "content_block_stop", "index": 0})
                    stop = "end_turn"
                out += sse("message_delta", {"type": "message_delta",
                           "delta": {"stop_reason": stop},
                           "usage": {"output_tokens": 5}})
                out += sse("message_stop", {"type": "message_stop"})
                self.send_response(200)
                self.send_header("content-type", "text/event-stream")
                self.end_headers()
                self.wfile.write(out)
                outer.requests.append((arrival, time.perf_counter(), body))

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.url = f"http://127.0.0.1:{self.server.server_port}"
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def close(self):
        self.server.shutdown()


def serane_env(url, home):
    env = dict(os.environ)
    env.update({"HOME": str(home), "ANTHROPIC_API_KEY": "proof-placeholder",
                "ANTHROPIC_BASE_URL": url, "NO_COLOR": "1"})
    for k in list(env):
        if k.startswith("SERANE_"):
            del env[k]
    return env


def prefix(serane, mode, home):
    mock = Mock("text")
    try:
        cmd = [str(serane), "-y", "--no-save", "--no-undo", "--no-mcp",
               "--no-instructions", "-s", "anthropic"]
        if mode == "exec":
            cmd += ["--tools", "exec"]
        r = run(cmd + ["hi"], cwd=REPO, env=serane_env(mock.url, home))
        if r.returncode != 0 or not mock.requests:
            return None, f"exit {r.returncode}: {(r.stderr or r.stdout)[:300]}"
        body = mock.requests[0][2]
        system = body.get("system", "")
        if isinstance(system, list):
            system = "".join(b.get("text", "") for b in system
                             if isinstance(b, dict))
        tools = body.get("tools", [])
        tools_json = json.dumps(tools, separators=(",", ":"))
        total = len(system) + len(tools_json)
        return {
            "system_chars": len(system), "tools_chars": len(tools_json),
            "tool_names": [t.get("name") for t in tools],
            "prefix_chars": total,
            "prefix_tokens_est_chars_div_4": round(total / 4),
        }, None
    finally:
        mock.close()


def search_latency(serane, home, searches=21):
    mock = Mock("search", searches)
    try:
        r = run([str(serane), "-y", "--no-save", "--no-undo", "--no-mcp",
                 "--no-instructions", "-s", "anthropic", "search please"],
                cwd=REPO, env=serane_env(mock.url, home))
        if r.returncode != 0:
            return None, f"exit {r.returncode}: {(r.stderr or r.stdout)[:300]}"
        gaps = [(mock.requests[i + 1][0] - mock.requests[i][1]) * 1000
                for i in range(len(mock.requests) - 1)]
        if len(gaps) < 2:
            return None, f"only {len(gaps)} search round trips captured"
        repeats = gaps[1:]
        return {
            "query": {"mode": "files", "glob": "src/*.cpp"},
            "searches": len(gaps), "first_ms": gaps[0],
            "repeat_median_ms": statistics.median(repeats),
            "repeat_min_ms": min(repeats),
            "raw_ms": [round(x, 3) for x in gaps],
            "note": "response-sent to next-request-arrival on loopback; "
                    "includes client round-trip processing",
        }, None
    finally:
        mock.close()


def build_config(serane):
    """CMake cache values next to the binary, so size is never unlabeled."""
    cache = serane.parent / "CMakeCache.txt"
    out = {}
    if cache.exists():
        for line in cache.read_text(errors="replace").splitlines():
            for key in ("CMAKE_BUILD_TYPE", "SERANE_PIXEL_UI", "SERANE_EXEC",
                        "SERANE_STATIC"):
                if line.startswith(key + ":"):
                    out[key] = line.rsplit("=", 1)[-1]
    return out or {"note": "no CMakeCache.txt next to binary"}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--serane", default=str(REPO / "build" / "serane"))
    ap.add_argument("--runs", type=int, default=100)
    args = ap.parse_args()
    serane = Path(args.serane).resolve()
    failures = []
    if not serane.exists():
        print(f"serane binary not found: {serane}", file=sys.stderr)
        return 2

    found = {"serane": serane}
    missing = []
    for name in HARNESSES:
        p = shutil.which(name)
        if p:
            found[name] = Path(p).resolve()
        else:
            missing.append(name)

    results = {
        "measured_at_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "platform": {"system": platform.system(), "release": platform.release(),
                     "machine": platform.machine(),
                     "python": platform.python_version()},
        "repo_commit": run(["git", "-C", str(REPO), "rev-parse", "HEAD"]
                           ).stdout.strip(),
        "serane_build_config": build_config(serane),
        "binaries": {}, "not_installed_not_measured": missing,
        "failures": failures,
    }
    scratch = REPO / "build" / "proof-tmp"
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as tmp:
        for name, p in found.items():
            stripped, stripped_gzip, err = stripped_size(p, tmp)
            if err:
                failures.append(f"{name}: {err}")
            results["binaries"][name] = {
                "path": str(p), "version": version_of(p),
                "on_disk_bytes": p.stat().st_size,
                "stripped_bytes": stripped,
                "gzip9_bytes_of_stripped": stripped_gzip,
                "sha256": hashlib.sha256(p.read_bytes()).hexdigest(),
            }
        results["startup_version"], f = startup(found, args.runs)
        failures += f
        home = Path(tmp) / "home"
        home.mkdir()
        results["serane_token_prefix"] = {}
        for mode in ("core", "exec"):
            val, err = prefix(serane, mode, home)
            results["serane_token_prefix"][mode] = val
            if err:
                failures.append(f"prefix {mode}: {err}")
        val, err = search_latency(serane, home)
        results["serane_search"] = val
        if err:
            failures.append(f"search: {err}")
    tracked = run(["git", "-C", str(REPO), "ls-files"]).stdout.splitlines()
    results["repo_tracked_files"] = len(tracked)

    (HERE / "results.json").write_text(json.dumps(results, indent=2) + "\n")
    (HERE / "RESULTS.md").write_text(render(results))
    print(render(results))
    return 1 if failures else 0


def mb(n):
    return "—" if n is None else f"{n / 1e6:.2f} MB ({n:,} B)"


def render(r):
    lines = [
        "# Serane proof — measured results",
        "",
        f"Measured {r['measured_at_utc']} on {r['platform']['system']} "
        f"{r['platform']['machine']} (kernel {r['platform']['release']}), "
        f"repo commit `{r['repo_commit'][:12]}`, "
        f"{r['repo_tracked_files']} tracked files. "
        f"Serane build config: {r.get('serane_build_config', {})}. "
        "Regenerate with `python3 benchmarks/proof/proof.py`; "
        "raw timings in `results.json`.",
        "",
        "| Binary | Version | On disk | Stripped | gzip-9 | "
        "`--version` median | p95 |",
        "|---|---|---:|---:|---:|---:|---:|",
    ]
    for name, b in r["binaries"].items():
        s = r["startup_version"][name]
        lines.append(
            f"| {name} | {b['version']} | {mb(b['on_disk_bytes'])} | "
            f"{mb(b['stripped_bytes'])} | {mb(b['gzip9_bytes_of_stripped'])} | "
            f"{s['median_ms']:.2f} ms | {s['p95_ms']:.2f} ms |")
    if r["not_installed_not_measured"]:
        lines += ["", "Not installed on this machine, therefore **not "
                  "measured**: " + ", ".join(r["not_installed_not_measured"])
                  + ". Any numbers for them elsewhere are labeled claims, "
                  "not measurements from this run."]
    p = r["serane_token_prefix"]
    lines += ["", "## Serane fixed token prefix (mock Anthropic capture)",
              "", "| Mode | System chars | Tools chars | Tools | "
              "Prefix est. tokens (chars/4) |", "|---|---:|---:|---|---:|"]
    for mode, v in p.items():
        if v:
            lines.append(f"| {mode} | {v['system_chars']:,} | "
                         f"{v['tools_chars']:,} | "
                         f"{', '.join(v['tool_names'])} | "
                         f"~{v['prefix_tokens_est_chars_div_4']:,} |")
    s = r["serane_search"]
    if s:
        lines += ["", "## Serane repeat search",
                  "", f"Files-mode search (`glob: src/*.cpp`) in this repo, "
                  f"{s['searches']} searches in one session via mock tool "
                  f"calls: first {s['first_ms']:.2f} ms, repeat median "
                  f"**{s['repeat_median_ms']:.2f} ms**, repeat min "
                  f"{s['repeat_min_ms']:.2f} ms. {s['note']}."]
    if r["failures"]:
        lines += ["", "## Failures in this run", ""]
        lines += [f"- {f}" for f in r["failures"]]
    lines.append("")
    return "\n".join(lines)


if __name__ == "__main__":
    sys.exit(main())
