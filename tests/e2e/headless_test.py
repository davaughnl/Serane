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

SERANE = os.path.abspath(sys.argv[1])


def check(condition, label, detail=""):
    if not condition:
        raise AssertionError(f"{label}\n{detail}")
    print("ok:", label, flush=True)


def wait_for(condition, seconds=10):
    deadline = time.time() + seconds
    while time.time() < deadline and not condition():
        time.sleep(0.02)
    return condition()


# ---- What the model answers, as (delta, finish reason)

def says(text, finish="stop"):
    return {"content": text}, finish


def thinks(text, finish="stop"):
    return {"reasoning_content": text}, finish


def bash(command, **more):
    arguments = json.dumps({"command": command, **more})
    call = {"index": 0, "id": "call", "type": "function", "function": {"name": "bash", "arguments": arguments}}
    return {"tool_calls": [call]}, "tool_calls"


DONE = says("All done.")


def model(script, bodies):
    """A model that gives these replies, the last one again and again, and keeps what it was asked."""

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            bodies.append(json.loads(self.rfile.read(int(self.headers["Content-Length"]))))
            delta, finish = script[min(len(bodies), len(script)) - 1]
            events = ({"choices": [{"index": 0, "delta": delta}]},
                      {"choices": [{"index": 0, "delta": {}, "finish_reason": finish}],
                       "usage": {"prompt_tokens": 10, "completion_tokens": 5}})
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            for event in events:
                self.wfile.write(b"data: " + json.dumps(event).encode() + b"\n\n")
            self.wfile.write(b"data: [DONE]\n\n")

    return Handler


class Run:
    """One prompt run against such a model, to its end."""

    def __init__(self, stack, script, interrupt=None):
        self.bodies = []
        home = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        tmp = stack.enter_context(tempfile.TemporaryDirectory())  # not in the home folder, which is shown as ~
        self.work = home / "work"
        self.work.mkdir()
        models = home / "models.json"
        provider = {"api": "openai-completions", "baseUrl": serve(stack, model(script, self.bodies)) + "/v1",
                    "requiresKey": False, "models": [{"id": "m", "contextWindow": 100000, "maxTokens": 4096}]}
        models.write_text(json.dumps({"providers": {"mock": provider}}))
        env = {"PATH": os.environ["PATH"], "HOME": str(home), "TMPDIR": tmp, "SERANE_USAGE_LOG": "off",
               "SERANE_MODELS_FILE": str(models)}
        argv = [SERANE, "-s", "mock", "-m", "m", "-y", "--no-mcp", "--no-color", "do the task"]
        process = subprocess.Popen(argv, cwd=self.work, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, text=True)
        if interrupt:
            check(wait_for(lambda: interrupt(self)), "the run gets to where it is interrupted")
            process.send_signal(signal.SIGINT)
        # Also fails if something left running keeps our end of the output open.
        self.out = process.communicate(timeout=30)[0]
        self.code = process.returncode


# ---- Replies that stop short

SHORT = (("only thinks", thinks("Next I should run the tests."), "no text"),
         ("is empty", says(""), "no text"),
         ("is blank", says(" \n"), "no text"),
         ("is cut off while thinking", thinks("Hmm", "length"), "cut off"),
         ("is cut off", says("Let me now", "length"), "cut off"))


def test_a_short_reply_is_followed_up(stack):
    for name, first, said in SHORT:
        run = Run(stack, [first, bash("echo went-on > on.txt"), DONE])
        check(run.code == 0 and len(run.bodies) == 3 and (run.work / "on.txt").exists() and
              said in run.bodies[1]["messages"][-1]["content"], f"a reply that {name} is followed up", run.out)
        kept = [m for m in run.bodies[1]["messages"] if m["role"] == "assistant"]
        check(len(kept) == (name == "is cut off"), "only what it said stays in the conversation", str(kept))


def test_follow_ups_run_out(stack):
    run = Run(stack, [thinks("Hmm")])
    check(run.code == 1 and len(run.bodies) == 4 and "sent no reply" in run.out,
          "after 3 follow-ups it gives up, and fails", run.out)
    run = Run(stack, [says("more", "length")])
    check(run.code == 1 and len(run.bodies) == 4, "and so does a reply that is always cut off", run.out)
    silent = says("")
    run = Run(stack, [silent, silent, bash("true"), silent, silent, silent, DONE])
    check(run.code == 0 and len(run.bodies) == 7, "a tool call starts the count again", run.out)


# ---- Processes

def alive(pid_file):
    try:
        os.kill(int(pid_file.read_text()), 0)
        return True
    except (OSError, ValueError):
        return False


def test_background_processes_outlive_the_run(stack):
    # Prints all the time, so it would die of SIGPIPE if nothing read its output.
    ticks = "i=0; while :; do i=$((i+1)); echo tick $i; sleep 0.05; done"
    for name, command in (("a command still running", f"echo $$ > pid; {ticks}"),
                          ("a background job that holds the output", f"({ticks}) & echo $! > pid")):
        run = Run(stack, [bash(command, wait_ms=500), DONE])
        pid = run.work / "pid"
        try:
            log = Path(re.search(r"output in (\S+),", run.out).group(1))
            size = log.stat().st_size
            check(run.code == 0 and wait_for(lambda: log.stat().st_size > size + 100) and alive(pid),
                  f"{name} outlives the run, and its log goes on", run.out)
            lines = log.read_text().splitlines()
            numbers = [int(line.split()[1]) for line in lines[:-1]]
            check(numbers == list(range(1, len(numbers) + 1)), "nothing it printed is lost in between",
                  str(lines[:80]))
            stop = re.search(r"stop it with: (kill -- -\d+)", run.out).group(1)
            subprocess.run(["bash", "-c", stop], check=True)
            check(wait_for(lambda: not alive(pid)), "the command shown stops it", stop)
        finally:
            if alive(pid):
                os.kill(int(pid.read_text()), signal.SIGKILL)
    check("Processes keep running after you finish" in run.bodies[0]["messages"][0]["content"], "the model is told")


def test_processes_that_still_stop(stack):
    forever = "echo $$ > pid; exec sleep 60"
    run = Run(stack, [bash(forever, tty=True, wait_ms=500), DONE])
    check("stopping these processes" in run.out and wait_for(lambda: not alive(run.work / "pid")),
          "one with a terminal still stops", run.out)
    run = Run(stack, [bash(forever, wait_ms=300), bash("touch second; sleep 60")],
              interrupt=lambda r: (r.work / "second").exists())
    check(run.code == 130 and wait_for(lambda: not alive(run.work / "pid")), "Ctrl-C stops them all", run.out)


with contextlib.ExitStack() as stack:
    for test in (test_a_short_reply_is_followed_up, test_follow_ups_run_out,
                 test_background_processes_outlive_the_run, test_processes_that_still_stop):
        test(stack)
print("all headless tests passed")
