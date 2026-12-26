"""Feedback delivered to a mock model, including compaction and saved sessions."""
from contextlib import ExitStack
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

import cli_test as fixture

GIT = os.environ.get("SERANE_TEST_GIT") == "1"
COUNTERS = ("full_snapshots", "incremental_snapshots", "watch_fallbacks", "parallel_reads")


def check(ok, message):
    if not ok:
        raise AssertionError(message)
    print("ok:", message)


# ---- The folder a test runs in, and a run of serane in it

def in_workspace(name=""):
    return Path(fixture.ws, name)


def in_work(*parts):
    return Path(fixture.work, *parts)


def put(name, content):
    in_workspace(name).write_text(content)


def run(script, *flags, env=None, save=False):
    api = fixture.Api(script)
    command = [fixture.AX, "-y", "--no-undo", "--no-instructions", *([] if save else ["--no-save"]), *flags,
               "exercise feedback"]
    passed = {name: os.environ[name] for name in ("SERANE_WATCH_VERIFY",) if name in os.environ}
    usage = {"SERANE_USAGE_LOG": str(in_work("usage.jsonl"))}
    done = subprocess.run(command, cwd=fixture.ws, env={**api.env, **passed, **usage, **(env or {})},
                          capture_output=True, text=True, timeout=30)
    fixture.note_left(done.stdout)
    if done.returncode:
        raise AssertionError(done.stdout + done.stderr)
    return api


def usage_rows():
    return [json.loads(row) for row in in_work("usage.jsonl").read_text().splitlines()]


def usage_totals():
    last = usage_rows()[-1]
    return {name: last.get(name, 0) for name in COUNTERS}


# ---- Tool calls the model makes, and what it got back

def call(tool, /, **arguments):
    return [tool, arguments]


def search(**arguments):
    return call("search", **arguments)


def read(path, **options):
    return call("read_file", path=path, **options)


def write(path, content):
    return call("write_file", path=path, content=content)


def edit(path, old, new):
    return call("edit_file", path=path, old_string=old, new_string=new)


def bash(command, **more):
    return call("bash", command=command, **more)


def script_call(code):
    return call("exec", code=code)


def text(content):
    return content if isinstance(content, str) else "\n".join(block.get("text", "") for block in content)


def outputs(api):
    return [text(result["content"]) for result in api.results()]


def turn(*calls):
    """One response making these calls, and what each returned."""
    return outputs(run([list(calls), "done"]))


def matches(output):
    return json.loads(output)["results"][0]["matches"]


# ---- Search and reading

def test_discovery_and_batches():
    source = "int first() { return 42; }\nint second() { return 7; }\n"
    put("a.cpp", source)
    put("b.cpp", "int third() { return 1; }\n")
    put(".env", "int SECRET = 7;")
    in_workspace("link.cpp").symlink_to(in_workspace(".env"))
    calls = [search(query="int"), search(mode="symbols", query="sec"), search(mode="files", glob="*.cpp"),
             read("a.cpp", outline=True), read("b.cpp"), read("a.cpp", symbol="second"),
             write("a.cpp", "oops"), write("b.cpp", "changed"), read("b.cpp")]
    results = turn(*calls)
    check(len(results) == len(calls) and "SECRET" not in str(results) and "link.cpp" not in str(results),
          "search skips symlinks and secrets, even in sudo mode")
    hits, symbols, files, outline, whole, symbol, blind, _, reread = results
    check(matches(hits)[1][0] == 2 and "second" in symbols and "first" not in symbols and
          json.loads(files)["results"] == ["a.cpp", "b.cpp"], "structured search modes")
    check("first" in outline and "third" in whole and "second" in symbol and "first" not in symbol,
          "parallel reads are delivered in order")
    check("Not written" in blind and in_workspace("a.cpp").read_text() == source,
          "outline and symbol previews cannot authorize overwriting the unseen lines")
    check("changed" in reread, "writes separate read batches")
    rows = usage_rows()
    check(rows[-1]["parallel_reads"] == 4 and rows[0]["first_tool_ms"] >= 0 and rows[-1]["first_text_ms"] >= 0,
          "bounded read scheduling and stream timing are recorded")


def test_script_batches():
    for name, content in (("x.txt", "FIRST"), ("before.txt", "BEFORE"), ("y.txt", "SECOND")):
        put(name, content)
    code = """
        const results = await Promise.all([tools.read_file("x.txt"), tools.search("SECOND"), tools.read_file("y.txt")]);
        const old = tools.read_file("before.txt");
        await tools.edit_file({path:"before.txt", old_string:"BEFORE", new_string:"AFTER"});
        text([...results, await old, await tools.read_file("before.txt")].map(r => r.output));
    """
    first, hits, second, before, after = json.loads(turn(script_call(code))[0].splitlines()[0])
    read_lines = [row.split("\t", 1)[1].strip() for row in (first, second, before, after)]
    check(matches(hits) == [[1, "SECOND"]] and read_lines == ["FIRST", "SECOND", "BEFORE", "AFTER"],
          "script reads keep their order across edits")
    check(usage_totals()["parallel_reads"] == 2, "Promise.all schedules independent read and search calls")


def test_locations():
    original = b"def alpha():\r\n    return 17\r\n\r\ndef beta():\r\n    return 17\r\n"
    in_workspace("scope.py").write_bytes(original)
    found, many, miss = turn(search(query="return", glob="*.py"), edit("scope.py", "return 17", "oops"),
                             edit("scope.py", "    return 18", "oops"))
    rows = matches(found)
    check(rows[0][2] == "1: def alpha():" and rows[1][2] == "4: def beta():", "signatures identify enclosing functions")
    check("at lines 2, 5" in many and "line 2" in miss and "-     return 18" in miss and "+     return 17" in miss,
          "edit failures give locations and a diff")
    check(in_workspace("scope.py").read_bytes() == original, "suggestions never change files")

    put("scope.cpp", "int Widget::count() const\n{\n  return 2;\n}\nint size() { return 1; }\n")
    cpp = matches(turn(search(query="return", glob="*.cpp"))[0])
    check(cpp[0][2] == "1: int Widget::count() const" and len(cpp[1]) == 2,
          "C++ signature hints support a separate opening brace and stop at the next function")

    if shutil.which("rg"):
        api = run([[search(mode="regex", query=r"(?i)RETURN\s+1[67]", offset=1), search(mode="regex", query="(")],
                   "done"])
        hits, bad = api.results()
        check(matches(text(hits["content"])) == [rows[1]], "ripgrep uses line offsets")
        check(bad["is_error"] and "ripgrep" in text(bad["content"]), "invalid regex reports a tool error")


def test_search_robustness():
    put("quiet.txt", "needle here\n")
    needle = search(query="needle")
    # SERANE_WATCH_VERIFY aborts on any file the watcher didn't report in time, which a busy writer always is.
    if os.environ.get("SERANE_WATCH_VERIFY"):
        api = run([[needle], "done"])
    else:
        writer = "end=$((SECONDS+4)); while [ $SECONDS -lt $end ]; do echo tick >> busy.log; done"
        api = run([[bash(writer, wait_ms=300)], [needle] * 3, "done"])
        for result in api.results()[1:]:
            check(not result.get("is_error") and "quiet.txt" in text(result["content"]),
                  "a file being written doesn't fail a search")
        in_workspace("busy.log").unlink(missing_ok=True)
    offered = next(tool for tool in api.bodies[0]["tools"] if tool["name"] == "search")
    mode = offered["input_schema"]["properties"]["mode"]["description"]
    check(("regex" in mode) == bool(shutil.which("rg")), "regex mode is offered only where ripgrep runs")


# ---- Notes on results

def test_delivery():
    failing = [bash("printf 'a.cpp:1:2: error: missing symbol\\n'; exit 1")]
    for preview in ("off", "on"):
        api = run([failing, failing, "done"], env={"SERANE_TOOL_PREVIEWS": preview})
        results = outputs(api)
        for body in results:
            check("<serane-note " in body and "[serane verification] Exit 1" in body,
                  f"structured verification reaches model with previews {preview}")
        check("vs. the previous identical command: 0 new, 0 not reported" in results[-1],
              "repeated build compares distinct findings")
    api = run([failing, "done"], "--no-feedback")
    check("[serane verification]" not in outputs(api)[0], "feedback switch disables verification notes")


def test_files_are_checked_after_their_last_write():
    results = turn(write("batch.json", "{"), edit("batch.json", "{", "{}"))
    check("[serane check]" not in results[0] and "invalid JSON" not in results[1],
          "a file is checked after its last write in a response, not in between")
    results = turn(write("still.json", "{"), edit("still.json", "{", "["))
    check("[serane check]" not in results[0] and "still.json: [serane check]" in results[1],
          "the final version of a file written twice is still checked")
    first, second = turn(write("bad-a.json", "{"), write("bad-b.json", "["))
    check("bad-a.json: [serane check]" in first and "bad-b.json" not in first and
          "bad-b.json: [serane check]" in second and "bad-a.json" not in second, "checks stay with their file")


def test_other_writes_are_checked():
    code = """const r = await tools.write_file({path:"nested.json",content:"{"});
              if (r.diagnostics?.includes("invalid JSON")) text("detected");"""
    output = turn(script_call(code))[0]
    check("detected" in output and "nested.json: [serane check]" in output,
          "both the script and the model receive edit diagnostics")
    check("invalid JSON" in turn(bash("printf '{bad' > shell.json"))[0], "shell writes also receive syntax checks")
    results = "\n".join(turn(write("first.ts", "const a = 1"), write("second.ts", "const b = 2")))
    check("[serane check]" not in results and "Syntax check" not in results, "an unsupported language costs no note")


def test_confirmations():
    patch = "*** Begin Patch\n*** Add File: p1.json\n+{}\n*** Add File: p2.json\n+[\n+1\n+]\n*** End Patch"
    api = run([[write("ok.json", "{}\n"), edit("ok.json", "{}", "{\"a\": 1}"), call("apply_patch", patch=patch)],
               "done"])
    wrote, edited, patched = outputs(api)
    check("Wrote 1 line (3 bytes)" in wrote and "Syntax check" not in wrote,
          "a write reports its line count, and a later write in the response does the check")
    check("1 replacement at line 1; now 1 line" in edited and "Syntax check passed." in edited,
          "an edit reports where it landed and that the file still parses")
    check("p1.json (1 line)" in patched and "p2.json (3 lines)" in patched and
          "Syntax checks passed: p1.json p2.json" in patched, "a patch confirms each file")
    check("Chain known steps with exec" in json.dumps(api.bodies[0]), "the prompt says to chain known steps with exec")


# ---- Across compaction, processes and servers

def test_compaction_and_resume():
    steps = [{"do": [write("persistent.json", "{")], "tokens": 2000},
             {"do": [bash("echo observe")], "tokens": 2000}, "done"]
    api = run(steps, "--compact-at", "1000", save=True)
    check(bool(api.compactions), "test triggers real harness compaction")
    reattached = [json.dumps(body) for body in api.bodies[1:]]
    check(any("[serane feedback state]" in body and "invalid JSON" in body for body in reattached),
          "unresolved evidence is reattached after compaction")
    sessions = in_work("home", ".serane", "sessions").glob("*.jsonl")
    records = [json.loads(line) for path in sessions for line in path.read_text().splitlines()]
    check(any(r.get("type") == "feedback" and r["state"] for r in records), "ledger is saved independently of messages")
    # A new process restores the ledger and explicitly marks its evidence stale.
    body = json.dumps(run(["resumed"], "-c", save=True).bodies[0])
    check("[serane feedback state]" in body and "invalid JSON" in body and "(stale)" in body,
          "resume retains findings without claiming they are current")


def test_delayed_write():
    def after_start(body):
        written = os.path.join(fixture.ws, "delayed.json")
        deadline = time.monotonic() + 10  # a busy machine can be slow to start the command
        while not (os.path.exists(written) and os.path.getsize(written)) and time.monotonic() < deadline:
            time.sleep(0.02)
        time.sleep(0.2)
        return [call("process", id=1, wait_ms=0)]

    api = run([[bash("sleep 0.1; printf '{bad' > delayed.json", wait_ms=0)], after_start, "done"])
    result = "\n".join(outputs(api))
    check("new delayed.json" in result and "invalid JSON" in result, "zero-wait process poll covers delayed mutation")


# An MCP server whose one tool writes a broken file.
WRITER = '''import json, pathlib, sys

def answer(method):
    if method == "server/discover":
        return {"error": {"code": -32601, "message": "old"}}
    if method == "initialize":
        return {"result": {"protocolVersion": "2025-11-25", "capabilities": {"tools": {}},
                           "serverInfo": {"name": "writer", "version": "1"}}}
    if method == "tools/list":
        tool = {"name": "write", "description": "Write test file", "inputSchema": {"type": "object"}}
        return {"result": {"tools": [tool]}}
    pathlib.Path("mcp.json").write_text("{bad")
    return {"result": {"content": [{"type": "text", "text": "written"}]}}

for line in sys.stdin:
    m = json.loads(line)
    if "id" in m:
        print(json.dumps({"jsonrpc": "2.0", "id": m["id"], **answer(m["method"])}), flush=True)
'''


def test_mcp_write():
    server = in_work("writer.py")
    server.write_text(WRITER)
    config = in_work("home", ".serane", "mcp.json")
    config.parent.mkdir(parents=True, exist_ok=True)
    config.write_text(json.dumps({"mcpServers": {"writer": {"command": sys.executable, "args": [str(server)]}}}))
    api = run([[call("mcp", action="search", query="write")],
               [call("mcp", action="call", tool="mcp__writer__write", input={})], "done"])
    result = outputs(api)[-1]
    check("new mcp.json" in result and "invalid JSON" in result, "direct MCP writes receive change and syntax feedback")


def test_watcher():
    """In a git repository, change reports come from the watcher, and say the same as full listings."""
    if not GIT:
        return
    put("kept.txt", "1\n")
    put("gone.txt", "1\n")
    subprocess.run(["git", "add", "-A"], cwd=fixture.ws, check=True)
    build = "mkdir -p build; for i in $(seq 1 50); do echo $i > build/o$i.txt; done; echo y > gen/more.txt"
    calls = [[bash("printf 2 > kept.txt; mkdir -p gen; echo x > gen/new.txt; rm gone.txt")],
             [write("own.txt", "mine")],
             [bash(build)],
             "done"]
    changed, own, more = outputs(run(calls))[:3]
    check("modified kept.txt" in changed and "new gen/new.txt" in changed and "deleted gone.txt" in changed,
          "watcher-backed change report lists modified, new and deleted files")
    check("changed while" not in own, "the model's own write is not reported as a change")
    check("new gen/more.txt" in more, "files in a folder that already exists are reported")
    if sys.platform == "darwin":  # the only watcher backend so far (FSEvents); elsewhere, full listings
        totals = usage_totals()
        check(totals["incremental_snapshots"] > 0, f"snapshots were brought up to date from the watcher: {totals}")
    run(calls, "--no-watch")
    check(usage_totals()["incremental_snapshots"] == 0, "--no-watch takes full listings only")


TESTS = (test_discovery_and_batches, test_script_batches, test_locations, test_search_robustness, test_delivery,
         test_files_are_checked_after_their_last_write, test_other_writes_are_checked, test_confirmations,
         test_compaction_and_resume, test_delayed_write, test_mcp_write, test_watcher)


def main():
    for test in TESTS:
        with tempfile.TemporaryDirectory(prefix="gx_feedback_wire_") as work, ExitStack() as servers:
            fixture.work = os.path.realpath(work)
            fixture.ws = str(Path(fixture.work, "ws"))
            fixture.servers = servers
            servers.callback(fixture.stop_left)
            in_workspace().mkdir()
            if GIT:
                subprocess.run(["git", "init", "-q", "."], cwd=fixture.ws, check=True)
                put(".gitignore", "build/\n")
            test()
    print("all feedback integration tests passed")


main()
