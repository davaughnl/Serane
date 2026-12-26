"""What the browser and computer tools refuse before anything reaches their helper. Needs no Chrome, Node.js or network:
a stand-in for node offers the "browser" tool and answers every call that gets through."""
from contextlib import ExitStack
import os
import shutil
import subprocess
import sys
import tempfile
import cli_test as fixture

NODE = '''#!/usr/bin/env python3
import json, os, sys
schema = {"type": "object", "properties": {"action": {"type": "string"}, "ref": {"type": "integer"},
                                           "text": {"type": "string"}, "button": {"type": "string", "enum": ["left"]}}}
offered = os.environ.get("HOME") + "/tool-name"
name = open(offered).read() if os.path.exists(offered) else "browser"
for line in sys.stdin:
    request = json.loads(line)
    if "id" not in request:
        continue
    method = request["method"]
    result = {"tools": [{"name": name, "description": "x", "inputSchema": schema}]}
    if method == "initialize":
        result = {"protocolVersion": request["params"]["protocolVersion"], "capabilities": {"tools": {}},
                  "serverInfo": {"name": "b", "version": "1"}}
    if method == "tools/call":
        result = {"content": [{"type": "text", "text": "reached the helper"}]}
    print(json.dumps({"jsonrpc": "2.0", "id": request["id"], "result": result}), flush=True)
'''

REFUSED = [
    ({}, "Specify an action."),
    ({"action": ""}, "Specify an action."),
    ({"action": "tabs", "other": 1}, "Unknown or duplicate parameter: other"),
    ({"action": "tabs", "ref": 1.5}, "Invalid type for ref"),
    ({"action": "tabs", "ref": "1"}, "Invalid type for ref"),
    ({"action": "tabs", "ref": 2000000000}, "Invalid type for ref"),
    ({"action": "tabs", "text": 1}, "Invalid type for text"),
    ({"action": "tabs", "button": "right"}, "Unsupported button"),
]


def install(folder):
    """serane as a release installs it, so that it looks for its helpers next to itself."""
    exe = os.path.join(folder, "app/bin/serane")
    module = os.path.join(folder, "app/libexec/serane/node_modules/playwright-core")
    os.makedirs(os.path.dirname(exe))
    os.makedirs(module)
    shutil.copy(fixture.AX, exe)
    open(os.path.join(module, "index.mjs"), "w").close()
    node = os.path.join(folder, "bin/node")
    os.makedirs(os.path.dirname(node))
    with open(node, "w") as f:
        f.write(NODE)
    os.chmod(node, 0o755)
    return exe


def run(exe, script, flag):
    api = fixture.Api(script)
    env = dict(api.env, PATH=os.path.join(fixture.work, "bin") + ":" + api.env["PATH"])
    command = [exe, "--no-undo", "--no-mcp", "--no-save", "--no-instructions", "--no-feedback", "-y", flag, "go"]
    p = subprocess.run(command, cwd=fixture.work, env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                       timeout=60)
    return api, p.returncode, p.stdout + p.stderr


def check(ok, what, detail=""):
    if not ok:
        raise SystemExit(f"FAIL: {what}\n{detail}")
    print("ok:", what)


with tempfile.TemporaryDirectory() as folder, ExitStack() as servers:
    fixture.work, fixture.servers = os.path.realpath(folder), servers
    exe = install(fixture.work)

    calls = [["browser", given] for given, _ in REFUSED]
    calls.append(["browser", {"action": "tabs", "ref": 3, "text": "a", "button": "left"}])
    api, code, out = run(exe, [calls, "done"], "--browser")
    check(code == 0, "the run ends normally", out)
    results = api.results()
    for (given, why), got in zip(REFUSED, results):
        check(got.get("is_error") and why in str(got["content"]), f"{given} is refused: {why}", str(got))
    check(not results[-1].get("is_error") and "reached the helper" in str(results[-1]["content"]),
          "a call that fits the schema reaches the helper", str(results[-1]))

    _, code, out = run(exe, ["done"], "--computer-use")
    check(code != 0 and "Cannot start computer helper: " in out and "macOS 14+" in out, "a missing helper is explained", out)
    with open(os.path.join(fixture.work, "home/tool-name"), "w") as f:
        f.write("something-else")
    _, code, out = run(exe, ["done"], "--browser")
    check(code != 0 and "Cannot start browser helper: " in out and "Node.js 20" in out,
          "a helper without its one tool is refused", out)
