"""Wakes: an idle interactive session starts a turn by itself when a rule the model set fires."""
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack

import cli_test as fixture


def check(ok, message):
    if not ok:
        raise AssertionError(message)
    print("ok:", message)


class Session:
    """pikachu in interactive mode with stdin kept open, so it waits at the prompt instead of exiting."""

    def __init__(self, script, *flags, env=None):
        self.api = fixture.Api(script)
        command = [fixture.AX, "-y", "--no-undo", "--no-instructions", "--no-save", "--no-color", *flags]
        self.out_path = pathlib.Path(fixture.work, "out.txt")
        self.out = open(self.out_path, "w")
        self.proc = subprocess.Popen(command, cwd=fixture.ws, env={**self.api.env, **(env or {})},
                                     stdin=subprocess.PIPE, stdout=self.out, stderr=subprocess.STDOUT, text=True)

    def send(self, line):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()

    def wait_for(self, n, timeout=15):
        deadline = time.time() + timeout
        while len(self.api.bodies) < n and time.time() < deadline:
            time.sleep(0.05)
        check(len(self.api.bodies) >= n, f"request {n} arrived (got {len(self.api.bodies)})")

    def stays(self, n, seconds):
        time.sleep(seconds)
        check(len(self.api.bodies) == n, f"nothing more than {n} requests after {seconds} s (got {len(self.api.bodies)})")

    def prompt(self, i):
        """What the user message of request i says (the last one in it)."""
        last = [m for m in self.api.bodies[i]["messages"] if m["role"] == "user"][-1]
        return json.dumps(last["content"])

    def tools(self, i=0):
        return [t["name"] for t in self.api.bodies[i].get("tools", [])]

    def finish(self):
        self.proc.stdin.close()
        try:
            self.proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            raise
        self.out.close()
        return self.out_path.read_text()


def background(command):
    return [["bash", {"command": command, "wait_ms": 100}]]


def test_process_exit():
    s = Session([background("sleep 1; exit 3"), [["wake", {"process": 1, "note": "fix the failures"}]], "waiting", "done"])
    s.send("start the build")
    s.wait_for(1)
    check("wake" in s.tools(), "interactive sessions offer the wake tool")
    s.wait_for(4)
    prompt = s.prompt(3)
    check("Woken by your wake rules" in prompt and "exit 3" in prompt and "fix the failures" in prompt,
          "the process ending wakes the idle session, with the exit and the note")
    out = s.finish()
    check("woken: " in out, "the terminal shows that the turn was woken")


def test_output():
    s = Session([background("sleep 1; echo ready-now; sleep 30"),
                 [["wake", {"process": 1, "output": "ready-now"}]], "waiting", "done"])
    s.send("start the server")
    s.wait_for(4)
    check('printed \\"ready-now\\"' in s.prompt(3), "printed text wakes the session")
    s.finish()


def test_timer():
    s = Session([[["wake", {"after_s": 1, "note": "look again"}]], "later", "done"])
    s.send("remind me")
    s.wait_for(3)
    check("the time came" in s.prompt(2) and "look again" in s.prompt(2), "after_s wakes once it is due")
    s.stays(3, 2)
    s.finish()


def test_files():
    if sys.platform != "darwin":
        return
    subprocess.run(["git", "init", "-q", "."], cwd=fixture.ws, check=True)
    s = Session([[["wake", {"files": "*.txt", "note": "rerun"}]],
                 [["write_file", {"path": "own.txt", "content": "mine"}]], "watching", "done"])
    s.send("watch the files")
    s.wait_for(3)
    s.stays(3, 3.5)  # the model's own write during its turn doesn't count, even after the quiet period
    pathlib.Path(fixture.ws, "ext.txt").write_text("theirs")
    s.wait_for(4, timeout=10)
    prompt = s.prompt(3)
    check("ext.txt" in prompt and "own.txt" not in prompt and "rerun" in prompt,
          "a file changed outside pikachu while it was idle wakes it, listing only that file")
    s.finish()


def test_chain_limit():
    s = Session([[["wake", {"every_s": 1}]], "again"], "--max-wakes", "2", env={"PIKACHU_WAKE_MIN_EVERY_S": "1"})
    s.send("tick")
    s.wait_for(4)  # the user's turn (2 requests), then 2 woken turns
    s.stays(4, 2.5)
    s.send("go on")
    s.wait_for(5)
    check("These wake rules fired before the user's message" in s.prompt(4),
          "rules that fired while paused reach the model with the user's next message")
    s.wait_for(6, timeout=5)
    out = s.finish()
    check("wake rules fired, but 2" in out, "pikachu says the rules paused at the chain limit")


def test_wakes_off():
    s = Session([[["wake", {"after_s": 2}]], "later"])
    s.send("remind me")
    s.wait_for(2)
    s.send("/wakes")
    s.send("/wakes off")
    s.stays(2, 3)
    out = s.finish()
    check("1: in " in out, "/wakes lists the rules")
    check("cancelled 1 wake rules" in out, "/wakes off cancels them")


def test_no_wake():
    s = Session(["hello"], "--no-wake")
    s.send("hi")
    s.wait_for(1)
    check("wake" not in s.tools(), "--no-wake doesn't offer the tool")
    s.send("/wakes")
    check("wakes are off" in s.finish(), "/wakes says they are off")
    code, out, api = fixture.one_shot(["hello"], "--no-save")
    check(code == 0 and "wake" not in [t["name"] for t in api.bodies[0].get("tools", [])],
          "one-shot runs don't offer the tool")


for test in (test_process_exit, test_output, test_timer, test_files, test_chain_limit, test_wakes_off, test_no_wake):
    with tempfile.TemporaryDirectory(prefix="gx_wake_") as work, ExitStack() as servers:
        fixture.work = os.path.realpath(work)
        fixture.ws = str(pathlib.Path(fixture.work, "ws"))
        fixture.servers = servers
        pathlib.Path(fixture.ws).mkdir()
        test()
print("all wake tests passed")
