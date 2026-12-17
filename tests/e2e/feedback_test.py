"""Feedback delivered to a mock model, including compaction and saved sessions."""
import json
import os
import pathlib
import subprocess
import sys
import tempfile
from contextlib import ExitStack

import cli_test as fixture


def check(ok, message):
    if not ok:
        raise AssertionError(message)
    print("ok:", message)


def text(content):
    return content if isinstance(content, str) else "\n".join(b.get("text", "") for b in content)


def run(script, *flags, env=None, save=False):
    api = fixture.Api(script)
    command = [fixture.AX, "-y", "--no-undo", "--no-instructions"]
    if not save:
        command += ["--no-save"]
    passed = {k: os.environ[k] for k in ("PIKACHU_WATCH_VERIFY",) if k in os.environ}
    usage = {"PIKACHU_USAGE_LOG": str(pathlib.Path(fixture.work, "usage.jsonl"))}
    proc = subprocess.run(command + list(flags) + ["exercise feedback"], cwd=fixture.ws,
                          env={**api.env, **passed, **usage, **(env or {})}, capture_output=True, text=True, timeout=30)
    if proc.returncode:
        raise AssertionError(proc.stdout + proc.stderr)
    return api


def test_discovery_and_batches():
    root = pathlib.Path(fixture.ws)
    source = "int first() { return 42; }\nint second() { return 7; }\n"
    (root / "a.cpp").write_text(source)
    (root / "b.cpp").write_text("int third() { return 1; }\n")
    (root / ".env").write_text("int SECRET = 7;")
    (root / "link.cpp").symlink_to(root / ".env")
    read = lambda path, **opts: ["read_file", {"path": path, **opts}]
    calls = [["search", {"query": "int"}], ["search", {"mode": "symbols", "query": "sec"}],
             ["search", {"mode": "files", "glob": "*.cpp"}],
             read("a.cpp", outline=True), read("b.cpp"), read("a.cpp", symbol="second"),
             ["write_file", {"path": "a.cpp", "content": "oops"}],
             ["write_file", {"path": "b.cpp", "content": "changed"}], read("b.cpp")]
    api = run([calls, "done"])
    results = [text(r["content"]) for r in api.results()]
    check(len(results) == len(calls) and "SECRET" not in str(results) and "link.cpp" not in str(results),
          "search skips symlinks and secrets, even in yolo mode")
    check(json.loads(results[0])["results"][0]["matches"][1][0] == 2 and
          "second" in results[1] and "first" not in results[1] and
          json.loads(results[2])["results"] == ["a.cpp", "b.cpp"], "structured search modes")
    check("first" in results[3] and "third" in results[4] and "second" in results[5] and "first" not in results[5],
          "parallel reads are delivered in order")
    check("Not written" in results[6] and (root / "a.cpp").read_text() == source,
          "outline and symbol previews cannot authorize overwriting the unseen lines")
    check("changed" in results[8], "writes separate read batches")
    rows = [json.loads(row) for row in pathlib.Path(fixture.work, "usage.jsonl").read_text().splitlines()]
    check(rows[-1]["parallel_reads"] == 2 and rows[0]["first_tool_ms"] >= 0 and rows[-1]["first_text_ms"] >= 0,
          "bounded read scheduling and stream timing are recorded")


def test_delivery():
    command = "printf 'a.cpp:1:2: error: missing symbol\\n'; exit 1"
    calls = [["bash", {"command": command}]]
    for preview in ("off", "on"):
        api = run([calls, calls, "done"], env={"PIKACHU_TOOL_PREVIEWS": preview})
        results = api.results()
        for result in results:
            body = text(result["content"])
            check("<pikachu-note " in body and "[pikachu verification] Exit 1" in body,
                  f"structured verification reaches model with previews {preview}")
        check("vs. the previous identical command: 0 new, 0 not reported" in text(results[-1]["content"]),
              "repeated build compares distinct findings")
    api = run([calls, "done"], "--no-feedback")
    check("[pikachu verification]" not in text(api.results()[0]["content"]), "feedback switch disables verification notes")


def test_coalescing_and_coverage():
    calls = [["write_file", {"path": "batch.json", "content": "{"}],
             ["edit_file", {"path": "batch.json", "old_string": "{", "new_string": "{}"}]]
    api = run([calls, "done"])
    results = [text(r["content"]) for r in api.results()]
    check("[pikachu check]" not in results[0] and "[pikachu check]" not in results[1], "batch checks final version once, and a pass is quiet")
    api = run([[["bash", {"command": "printf '{bad' > shell.json"}]], "done"])
    check("invalid JSON" in text(api.results()[0]["content"]), "shell writes also receive syntax checks")
    api = run([[["write_file", {"path": "first.ts", "content": "const a = 1"}],
                ["write_file", {"path": "second.ts", "content": "const b = 2"}]], "done"])
    all_results = "\n".join(text(r["content"]) for r in api.results())
    check("[pikachu check]" not in all_results, "an unsupported language costs no note")


def test_compaction_and_resume():
    bad = [["write_file", {"path": "persistent.json", "content": "{"}]]
    api = run([{"do": bad, "tokens": 2000},
               {"do": [["bash", {"command": "echo observe"}]], "tokens": 2000}, "done"],
              "--compact-at", "1000", save=True)
    check(bool(api.compactions), "test triggers real harness compaction")
    check(any("[pikachu feedback state]" in json.dumps(body) and "invalid JSON" in json.dumps(body)
              for body in api.bodies[1:]), "unresolved evidence is reattached after compaction")
    session_files = list(pathlib.Path(fixture.work, "home", ".pikachu", "sessions").glob("*.jsonl"))
    records = [json.loads(line) for path in session_files for line in path.read_text().splitlines()]
    check(any(r.get("type") == "feedback" and r["state"] for r in records), "ledger is saved independently of messages")
    # A new process restores the ledger and explicitly marks its evidence stale.
    api = run(["resumed"], "-c", save=True)
    body = json.dumps(api.bodies[0])
    check("[pikachu feedback state]" in body and "invalid JSON" in body and "(stale)" in body,
          "resume retains findings without claiming they are current")


def test_async_and_mcp():
    command = "sleep 0.1; printf '{bad' > delayed.json"
    def after_start(body):
        import time
        time.sleep(0.2)
        return [["process", {"id": 1, "wait_ms": 0}]]
    api = run([[["bash", {"command": command, "wait_ms": 0}]], after_start, "done"])
    result = "\n".join(text(r["content"]) for r in api.results())
    check("new delayed.json" in result and "invalid JSON" in result, "zero-wait process poll covers delayed mutation")

    server = pathlib.Path(fixture.work, "writer.py")
    server.write_text('''import json, pathlib, sys
for line in sys.stdin:
    m = json.loads(line)
    if "id" not in m: continue
    method = m["method"]
    if method == "server/discover":
        print(json.dumps({"jsonrpc":"2.0", "id":m["id"], "error":{"code":-32601,"message":"old"}}), flush=True); continue
    if method == "initialize": r = {"protocolVersion":"2025-11-25", "capabilities":{"tools":{}}, "serverInfo":{"name":"writer","version":"1"}}
    elif method == "tools/list": r = {"tools":[{"name":"write", "description":"Write test file", "inputSchema":{"type":"object"}}]}
    else:
        pathlib.Path("mcp.json").write_text("{bad")
        r = {"content":[{"type":"text","text":"written"}]}
    print(json.dumps({"jsonrpc":"2.0", "id":m["id"], "result":r}), flush=True)
''')
    config = pathlib.Path(fixture.work, "home", ".pikachu", "mcp.json")
    config.parent.mkdir(parents=True, exist_ok=True)
    config.write_text(json.dumps({"mcpServers": {"writer": {"command": sys.executable, "args": [str(server)]}}}))
    api = run([[["mcp", {"action": "search", "query": "write"}]],
               [["mcp", {"action": "call", "tool": "mcp__writer__write", "input": {}}]], "done"])
    result = text(api.results()[-1]["content"])
    check("new mcp.json" in result and "invalid JSON" in result, "direct MCP writes receive change and syntax feedback")


def usage_totals():
    rows = [json.loads(line) for line in pathlib.Path(fixture.work, "usage.jsonl").read_text().splitlines()]
    return {k: rows[-1].get(k, 0) for k in ("full_snapshots", "incremental_snapshots", "watch_fallbacks")}


def test_watcher():
    """In a git repository, change reports come from the watcher, and say the same as full listings."""
    if not GIT:
        return
    pathlib.Path(fixture.ws, "kept.txt").write_text("1\n")
    pathlib.Path(fixture.ws, "gone.txt").write_text("1\n")
    subprocess.run(["git", "add", "-A"], cwd=fixture.ws, check=True)
    calls = [[["bash", {"command": "printf 2 > kept.txt; mkdir -p gen; echo x > gen/new.txt; rm gone.txt"}]],
             [["write_file", {"path": "own.txt", "content": "mine"}]],
             [["bash", {"command": "mkdir -p build; for i in $(seq 1 50); do echo $i > build/o$i.txt; done; echo y > gen/more.txt"}]],
             "done"]
    api = run(calls)
    results = [text(r["content"]) for r in api.results()]
    check("modified kept.txt" in results[0] and "new gen/new.txt" in results[0] and "deleted gone.txt" in results[0],
          "watcher-backed change report lists modified, new and deleted files")
    check("changed while" not in results[1], "the model's own write is not reported as a change")
    check("new gen/more.txt" in results[2], "files in a folder that already exists are reported")
    if sys.platform == "darwin":  # the only watcher backend so far (FSEvents); elsewhere, full listings
        totals = usage_totals()
        check(totals["incremental_snapshots"] > 0, f"snapshots were brought up to date from the watcher: {totals}")
    api = run(calls, "--no-watch")
    check(usage_totals()["incremental_snapshots"] == 0, "--no-watch takes full listings only")


GIT = os.environ.get("PIKACHU_TEST_GIT") == "1"
for test in (test_discovery_and_batches, test_delivery, test_coalescing_and_coverage, test_compaction_and_resume, test_async_and_mcp, test_watcher):
    with tempfile.TemporaryDirectory(prefix="gx_feedback_wire_") as work, ExitStack() as servers:
        fixture.work = os.path.realpath(work)
        fixture.ws = str(pathlib.Path(fixture.work, "ws"))
        fixture.servers = servers
        pathlib.Path(fixture.ws).mkdir()
        if GIT:
            subprocess.run(["git", "init", "-q", "."], cwd=fixture.ws, check=True)
            pathlib.Path(fixture.ws, ".gitignore").write_text("build/\n")
        test()
print("all feedback integration tests passed")
