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
    """serane in interactive mode with stdin kept open, so it waits at the prompt instead of exiting.
    Leaving the block closes stdin, waits for serane to exit and puts what it printed in `output`."""

    def __init__(self, script, *flags, env=None):
        self.api = fixture.Api(script)
        self.command = [fixture.AX, "-y", "--no-undo", "--no-instructions", "--no-save", "--no-color", *flags]
        self.env = {**self.api.env, **(env or {})}
        self.out_path = pathlib.Path(fixture.work, "out.txt")
        self.output = ""

    def __enter__(self):
        self.out = open(self.out_path, "w")
        self.proc = subprocess.Popen(self.command, cwd=fixture.ws, env=self.env, stdin=subprocess.PIPE,
                                     stdout=self.out, stderr=subprocess.STDOUT, text=True)
        return self

    def __exit__(self, failed, *_):
        if failed:
            self.proc.kill()
            return
        self.proc.stdin.close()
        try:
            self.proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            raise
        self.out.close()
        self.output = self.out_path.read_text()

    def send(self, *lines):
        for line in lines:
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

    def prompt_has(self, request, message, *parts, without=()):
        """Checks what the last user message of a request says."""
        last = [m for m in self.api.bodies[request]["messages"] if m["role"] == "user"][-1]
        said = json.dumps(last["content"])
        check(all(p in said for p in parts) and not any(p in said for p in without), message)


def offers_wake(body):
    return "wake" in [t["name"] for t in body.get("tools", [])]


def wake(**rule):
    return [["wake", rule]]


def background(command):
    return [["bash", {"command": command, "wait_ms": 100}]]


def test_process_exit():
    script = [background("sleep 1; exit 3"), wake(process=1, note="fix the failures"), "waiting", "done"]
    with Session(script) as s:
        s.send("start the build")
        s.wait_for(1)
        check(offers_wake(s.api.bodies[0]), "interactive sessions offer the wake tool")
        s.wait_for(4)
        s.prompt_has(3, "the process ending wakes the idle session, with the exit and the note",
                     "Woken by your wake rules", "exit 3", "fix the failures")
    check("woken: " in s.output, "the terminal shows that the turn was woken")


def test_output():
    script = [background("sleep 1; echo ready-now; sleep 30"), wake(process=1, output="ready-now"), "waiting", "done"]
    with Session(script) as s:
        s.send("start the server")
        s.wait_for(4)
        s.prompt_has(3, "printed text wakes the session", 'printed \\"ready-now\\"')


def test_timer():
    with Session([wake(after_s=1, note="look again"), "later", "done"]) as s:
        s.send("remind me")
        s.wait_for(3)
        s.prompt_has(2, "after_s wakes once it is due", "the time came", "look again")
        s.stays(3, 2)


def test_files():
    if sys.platform != "darwin":
        return
    subprocess.run(["git", "init", "-q", "."], cwd=fixture.ws, check=True)
    own_write = [["write_file", {"path": "own.txt", "content": "mine"}]]
    with Session([wake(files="*.txt", note="rerun"), own_write, "watching", "done"]) as s:
        s.send("watch the files")
        s.wait_for(3)
        s.stays(3, 3.5)  # the model's own write during its turn doesn't count, even after the quiet period
        pathlib.Path(fixture.ws, "ext.txt").write_text("theirs")
        s.wait_for(4, timeout=10)
        s.prompt_has(3, "a file changed outside serane while it was idle wakes it, listing only that file",
                     "ext.txt", "rerun", without=("own.txt",))


def test_chain_limit():
    with Session([wake(every_s=1), "again"], "--max-wakes", "2", env={"SERANE_WAKE_MIN_EVERY_S": "1"}) as s:
        s.send("tick")
        s.wait_for(4)  # the user's turn (2 requests), then 2 woken turns
        s.stays(4, 2.5)
        s.send("go on")
        s.wait_for(5)
        s.prompt_has(4, "rules that fired while paused reach the model with the user's next message",
                     "These wake rules fired before the user's message")
        s.wait_for(6, timeout=5)
    check("wake rules fired, but 2" in s.output, "serane says the rules paused at the chain limit")


def test_wakes_off():
    with Session([wake(after_s=2), "later"]) as s:
        s.send("remind me")
        s.wait_for(2)
        s.send("/wakes", "/wakes off")
        s.stays(2, 3)
    check("1: in " in s.output, "/wakes lists the rules")
    check("cancelled 1 wake rules" in s.output, "/wakes off cancels them")


def test_no_wake():
    with Session(["hello"], "--no-wake") as s:
        s.send("hi")
        s.wait_for(1)
        check(not offers_wake(s.api.bodies[0]), "--no-wake doesn't offer the tool")
        s.send("/wakes")
    check("wakes are off" in s.output, "/wakes says they are off")
    code, _, api = fixture.one_shot(["hello"], "--no-save")
    check(code == 0 and not offers_wake(api.bodies[0]), "one-shot runs don't offer the tool")


for test in (test_process_exit, test_output, test_timer, test_files, test_chain_limit, test_wakes_off, test_no_wake):
    with tempfile.TemporaryDirectory(prefix="gx_wake_") as work, ExitStack() as servers:
        fixture.work = os.path.realpath(work)
        fixture.ws = str(pathlib.Path(fixture.work, "ws"))
        fixture.servers = servers
        pathlib.Path(fixture.ws).mkdir()
        test()
print("all wake tests passed")
