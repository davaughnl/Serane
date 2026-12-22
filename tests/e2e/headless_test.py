"""A single prompt with nobody watching: replies that stop short are followed up, and processes outlive the run."""
import contextlib
import http.server
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import time

from mock_http import serve

PIKACHU = os.path.abspath(sys.argv[1])


def check(condition, label, detail=""):
    if not condition:
        raise AssertionError(f"{label}\n{detail}")
    print("ok:", label, flush=True)


def wait_for(condition, seconds=10):
    end = time.time() + seconds
    while time.time() < end and not condition():
        time.sleep(0.02)
    return condition()


def bash(command, **more):
    return {"tool_calls": [{"index": 0, "id": "call", "type": "function", "function": {
        "name": "bash", "arguments": json.dumps({"command": command, **more})}}]}, "tool_calls"


class Run:
    """Runs one prompt against a model that gives these (delta, finish reason) replies, the last one again and again."""

    def __init__(self, stack, script, interrupt=None):
        self.bodies = []
        run = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_POST(self):
                run.bodies.append(json.loads(self.rfile.read(int(self.headers["Content-Length"]))))
                delta, finish = script[min(len(run.bodies), len(script)) - 1]
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                for event in ({"choices": [{"index": 0, "delta": delta}]},
                              {"choices": [{"index": 0, "delta": {}, "finish_reason": finish}],
                               "usage": {"prompt_tokens": 10, "completion_tokens": 5}}):
                    self.wfile.write(b"data: " + json.dumps(event).encode() + b"\n\n")
                self.wfile.write(b"data: [DONE]\n\n")

        home = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        tmp = stack.enter_context(tempfile.TemporaryDirectory())  # not in the home folder, which is shown as ~
        self.work = home / "work"
        self.work.mkdir()
        (home / "models.json").write_text(json.dumps({"providers": {"mock": {
            "api": "openai-completions", "baseUrl": serve(stack, Handler) + "/v1", "requiresKey": False,
            "models": [{"id": "m", "contextWindow": 100000, "maxTokens": 4096}]}}}))
        env = {"PATH": os.environ["PATH"], "HOME": str(home), "TMPDIR": tmp, "PIKACHU_USAGE_LOG": "off",
               "PIKACHU_MODELS_FILE": str(home / "models.json")}
        p = subprocess.Popen([PIKACHU, "-p", "mock", "-m", "m", "-y", "--no-mcp", "--no-color", "do the task"], cwd=self.work,
                             env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if interrupt:
            check(wait_for(lambda: interrupt(self)), "the run gets to where it is interrupted")
            p.send_signal(signal.SIGINT)
        # Also fails if something left running keeps our end of the output open.
        self.out = p.communicate(timeout=30)[0]
        self.code = p.returncode

    def last(self):
        return self.bodies[-1]["messages"]


DONE = ({"content": "All done."}, "stop")


def test_follow_ups(stack):
    for name, first, said in (("only thinks", ({"reasoning_content": "Next I should run the tests."}, "stop"), "no text"),
                              ("is empty", ({"content": ""}, "stop"), "no text"),
                              ("is blank", ({"content": " \n"}, "stop"), "no text"),
                              ("is cut off while thinking", ({"reasoning_content": "Hmm"}, "length"), "cut off"),
                              ("is cut off", ({"content": "Let me now"}, "length"), "cut off")):
        r = Run(stack, [first, bash("echo went-on > on.txt"), DONE])
        check(r.code == 0 and len(r.bodies) == 3 and (r.work / "on.txt").exists() and
              said in r.bodies[1]["messages"][-1]["content"], f"a reply that {name} is followed up", r.out)
        kept = [m for m in r.bodies[1]["messages"] if m["role"] == "assistant"]
        check(len(kept) == (name == "is cut off"), "only what it said stays in the conversation", str(kept))

    r = Run(stack, [({"reasoning_content": "Hmm"}, "stop")])
    check(r.code == 1 and len(r.bodies) == 4 and "sent no reply" in r.out, "after 3 follow-ups it gives up, and fails", r.out)
    r = Run(stack, [({"content": "more"}, "length")])
    check(r.code == 1 and len(r.bodies) == 4, "and so does a reply that is always cut off", r.out)
    silent = ({"content": ""}, "stop")
    r = Run(stack, [silent, silent, bash("true"), silent, silent, silent, DONE])
    check(r.code == 0 and len(r.bodies) == 7, "a tool call starts the count again", r.out)


def alive(path):
    try:
        os.kill(int(path.read_text()), 0)
        return True
    except (OSError, ValueError):
        return False


def test_processes(stack):
    # Prints all the time, so it would die of SIGPIPE if nothing read its output.
    ticks = "i=0; while :; do i=$((i+1)); echo tick $i; sleep 0.05; done"
    for name, command in (("a command still running", f"echo $$ > pid; {ticks}"),
                          ("a background job that holds the output", f"({ticks}) & echo $! > pid")):
        r = Run(stack, [bash(command, wait_ms=500), DONE])
        pid = r.work / "pid"
        try:
            log = Path(re.search(r"output in (\S+),", r.out).group(1))
            size = log.stat().st_size
            check(r.code == 0 and wait_for(lambda: log.stat().st_size > size + 100) and alive(pid),
                  f"{name} outlives the run, and its log goes on", r.out)
            lines = log.read_text().splitlines()
            numbers = [int(line.split()[1]) for line in lines[:-1]]
            check(numbers == list(range(1, len(numbers) + 1)), "nothing it printed is lost in between", str(lines[:80]))
            stop = re.search(r"stop it with: (kill -- -\d+)", r.out).group(1)
            subprocess.run(["bash", "-c", stop], check=True)
            check(wait_for(lambda: not alive(pid)), "the command shown stops it", stop)
        finally:
            if alive(pid):
                os.kill(int(pid.read_text()), signal.SIGKILL)
    check("Processes keep running after you finish" in r.bodies[0]["messages"][0]["content"], "the model is told")

    r = Run(stack, [bash("echo $$ > pid; exec sleep 60", tty=True, wait_ms=500), DONE])
    check("stopping these processes" in r.out and wait_for(lambda: not alive(r.work / "pid")),
          "one with a terminal still stops", r.out)
    r = Run(stack, [bash("echo $$ > pid; exec sleep 60", wait_ms=300), bash("touch second; sleep 60")],
            interrupt=lambda run: (run.work / "second").exists())
    check(r.code == 130 and wait_for(lambda: not alive(r.work / "pid")), "Ctrl-C stops them all", r.out)


with contextlib.ExitStack() as stack:
    test_follow_ups(stack)
    test_processes(stack)
print("all headless tests passed")
