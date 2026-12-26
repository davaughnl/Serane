"""`serane ask`: one prompt for scripts, and with --json exactly one object on stdout."""
import contextlib
import json
import os
from pathlib import Path
import pty
import select
import signal
import subprocess
import sys
import tempfile
import time

from mock_http import QuietHandler, serve

SERANE = os.path.abspath(sys.argv[1])
KEYS = {"final_output", "session_id", "tool_calls", "denied_approvals", "usage", "cost_usd", "stop_reason",
        "exit_code", "error"}


def check(condition, label, detail=""):
    if not condition:
        raise AssertionError(f"{label}\n{detail}")
    print("ok:", label, flush=True)


def says(text):
    return {"content": text}, "stop"


def calls(name, text="", **arguments):
    call = {"index": 0, "id": "c1", "type": "function", "function": {"name": name, "arguments": json.dumps(arguments)}}
    return {"content": text, "tool_calls": [call]}, "tool_calls"


class Model:
    """A model that gives these replies, the last one again and again, and keeps what it was asked.
    A reply that is a number is an HTTP error with that status; "hang" never answers."""

    def __init__(self, stack, *script):
        self.bodies = []
        self.home = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        self.work = self.home / "work"
        self.work.mkdir()
        outer = self

        class Handler(QuietHandler):
            def do_POST(self):
                outer.bodies.append(json.loads(self.rfile.read(int(self.headers["Content-Length"]))))
                reply = script[min(len(outer.bodies), len(script)) - 1]
                if reply == "hang":
                    time.sleep(3)
                    return
                if isinstance(reply, bytes):  # the body of a 413
                    self.send_response(413)
                    self.send_header("Content-Length", str(len(reply)))
                    self.end_headers()
                    self.wfile.write(reply)
                    return
                if isinstance(reply, int):
                    self.send_response(reply)
                    self.send_header("Content-Length", "21")
                    self.end_headers()
                    self.wfile.write(b'{"error":"no thanks"}')
                    return
                delta, finish = reply
                events = ({"choices": [{"index": 0, "delta": delta}]},
                          {"choices": [{"index": 0, "delta": {}, "finish_reason": finish}],
                           "usage": {"prompt_tokens": 10, "completion_tokens": 5}})
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                for event in events[:1] if finish is None else events:  # None: the stream is cut
                    self.wfile.write(b"data: " + json.dumps(event).encode() + b"\n\n")
                if finish is not None:
                    self.wfile.write(b"data: [DONE]\n\n")

        model = {"id": "m", "contextWindow": 100000, "maxTokens": 4096}
        provider = {"api": "openai-completions", "baseUrl": serve(stack, Handler) + "/v1", "requiresKey": False,
                    "models": [model]}
        (self.home / "models.json").write_text(json.dumps({"providers": {"mock": provider}}))
        self.env = {"PATH": os.environ["PATH"], "HOME": str(self.home), "SERANE_USAGE_LOG": "off",
                    "SERANE_MODELS_FILE": str(self.home / "models.json")}

    def argv(self, *args):
        return [SERANE, "-s", "mock", "-m", "m", "--no-mcp", *args]

    def run(self, *args, stdin=None):
        feed = {"input": stdin} if stdin is not None else {"stdin": subprocess.DEVNULL}
        return subprocess.run(self.argv(*args), cwd=self.work, env=self.env, capture_output=True, text=True,
                              timeout=30, **feed)

    def prompt(self):
        return json.dumps(self.bodies[0]["messages"][-1]["content"])


def only_object(run):
    """The one object on stdout, and nothing else there."""
    check(run.stdout.endswith("}\n") and run.stdout.count("\n") == 1, "stdout is one line", run.stdout + run.stderr)
    out = json.loads(run.stdout)
    check(set(out) == KEYS, "the object has its fields", run.stdout)
    check(out["exit_code"] == run.returncode, "exit_code is the exit status", run.stdout)
    return out


def test_a_reply_cut_twice(stack):
    model = Model(stack, ({"content": "First half, "}, "length"), ({"content": "lost"}, None), says("second half."))
    out = only_object(model.run("ask", "--json", "go"))
    check(out["final_output"] == "First half, second half.", "a retry keeps what it carried on from", out["final_output"])


def test_a_small_tokens_per_minute_limit(stack):
    refusal = b'{"error":{"message":"Request too large on tokens per minute (TPM): Limit 8000, Requested 10000"}}'
    model = Model(stack, refusal, says("short."))
    out = only_object(model.run("ask", "--json", "go"))
    asked = [b.get("max_completion_tokens", b.get("max_tokens")) for b in model.bodies]
    check(out["exit_code"] == 0 and asked == [4096, 4096 - 2000 - 256], "it asks for a reply that fits", f"{asked} {out}")


def test_an_answer(stack):
    model = Model(stack, calls("bash", "Looking.", command="echo from-bash"), says("It is done."))
    run = model.run("-y", "ask", "--json", "do the task")
    out = only_object(run)
    check(run.returncode == 0 and out["error"] is None and out["stop_reason"] == "end_turn", "it succeeds", run.stdout)
    check(out["final_output"] == "It is done.", "final_output is the last reply only", run.stdout)
    check(out["usage"] == {"input_tokens": 20, "output_tokens": 10, "cache_read_tokens": 0, "cache_write_tokens": 0},
          "usage counts both requests", run.stdout)
    check(out["cost_usd"] is None and out["denied_approvals"] == [], "an unknown cost is null", run.stdout)
    [call] = out["tool_calls"]
    check(call["name"] == "bash" and call["input"] == {"command": "echo from-bash"} and call["is_error"] is False and
          "from-bash" in call["preview"] and isinstance(call["duration_ms"], int), "the tool call is listed", run.stdout)
    check("Looking." in run.stderr and "It is done." in run.stderr and "bash" in run.stderr and "\x1b" not in run.stderr,
          "everything else is on stderr, without colour", run.stderr)
    shown = subprocess.run([SERANE, "sessions", out["session_id"]], cwd=model.work, env=model.env, capture_output=True,
                           text=True)
    check(shown.returncode == 0 and "do the task" in shown.stdout, "session_id is the saved conversation", shown.stdout)
    again = only_object(model.run("--session", out["session_id"], "ask", "--json", "more"))
    check(again["session_id"] == out["session_id"] and "do the task" in json.dumps(model.bodies[-1]),
          "and it can be continued", str(again))
    check(only_object(model.run("--no-save", "ask", "--json", "x"))["session_id"] is None,
          "without saving there is no session_id")


class Claude(QuietHandler):
    """The Messages API, whose models have known prices."""

    def do_POST(self):
        self.rfile.read(int(self.headers["Content-Length"]))
        events = [{"type": "message_start", "message": {"usage": {"input_tokens": 1000, "output_tokens": 0}}},
                  {"type": "content_block_start", "index": 0, "content_block": {"type": "text", "text": ""}},
                  {"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": "ok"}},
                  {"type": "content_block_stop", "index": 0},
                  {"type": "message_delta", "delta": {"stop_reason": "end_turn"}, "usage": {"output_tokens": 100}},
                  {"type": "message_stop"}]
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        for event in events:
            self.wfile.write(f"event: {event['type']}\ndata: {json.dumps(event)}\n\n".encode())


def test_cost(stack):
    model = Model(stack, says("unused"))
    env = dict(model.env, ANTHROPIC_API_KEY="k", ANTHROPIC_BASE_URL=serve(stack, Claude))
    out = only_object(subprocess.run([SERANE, "-s", "anthropic", "-m", "claude-opus-5-5", "--no-mcp", "ask", "--json", "hi"],
                                     cwd=model.work, env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                                     timeout=30))
    check(out["final_output"] == "ok" and out["cost_usd"] and 0 < out["cost_usd"] < 0.1, "a known price gives the cost",
          str(out))


def test_the_prompt_can_come_from_stdin(stack):
    model = Model(stack, says("ok"))
    out = only_object(model.run("ask", "--json", stdin="from the pipe\nsecond line\n"))
    check(out["final_output"] == "ok" and "from the pipe\\nsecond line" in model.prompt(), "stdin is the prompt",
          str(out))
    model = Model(stack, says("ok"))
    model.run("ask", "login", "please", stdin="ignored")
    check("login please" in model.prompt() and "ignored" not in model.prompt(),
          "arguments are the prompt, even ones that name a command", model.prompt())
    for stdin in ("", " \n"):
        run = Model(stack, says("ok")).run("ask", "--json", stdin=stdin)
        check(run.returncode == 2 and "needs a prompt" in only_object(run)["error"], "no prompt is a usage error",
              run.stderr)


def test_without_json(stack):
    model = Model(stack, says("plain answer"))
    run = model.run("ask", "hi")
    check(run.returncode == 0 and "plain answer" in run.stdout and "ask" not in model.prompt(),
          "ask alone answers like a single prompt", run.stdout)
    model = Model(stack, says("ok"))
    model.run("--", "ask", "me")
    check("ask me" in model.prompt(), "-- still sends a prompt that starts with ask", model.prompt())
    run = Model(stack, says("ok")).run("-a", "no-such-agent", "ask")
    check("needs a prompt" not in run.stderr, "after -a, ask is the agent's prompt", run.stderr)


def test_refused_approval(stack):
    model = Model(stack, calls("bash", command="touch made.txt"), says("unused"))
    run = model.run("--approvals", "ask", "ask", "--json", "do it")
    out = only_object(run)
    check(run.returncode == 1 and out["stop_reason"] == "denied" and out["error"], "a refused call fails", run.stdout)
    check(out["denied_approvals"] == [{"name": "bash", "input": {"command": "touch made.txt"}}], "and is listed",
          run.stdout)
    check(out["tool_calls"][0]["is_error"] and out["tool_calls"][0]["duration_ms"] == 0 and
          not (model.work / "made.txt").exists(), "and was not run", run.stdout)


def test_failures_print_an_object(stack):
    out = only_object(Model(stack, 400).run("ask", "--json", "hi"))
    check(out["exit_code"] == 1 and "no thanks" in out["error"], "an API error", str(out))
    out = only_object(Model(stack, says("")).run("ask", "--json", "hi"))
    check(out["exit_code"] == 1 and "no reply" in out["error"], "no reply", str(out))
    run = Model(stack, says("ok")).run("--session", "nope", "ask", "--json", "hi")
    check("nope" in only_object(run)["error"], "a run that never starts", run.stdout + run.stderr)
    run = Model(stack, says("ok")).run("ask", "--json", "-i", "hi")
    check(run.returncode == 2 and "--interactive" in only_object(run)["error"], "options that conflict", run.stderr)
    run = Model(stack, says("ok")).run("--json", "hi")
    check(run.returncode == 2 and not run.stdout and "only for serane ask" in run.stderr, "--json needs ask", run.stderr)


def test_interrupted(stack):
    model = Model(stack, "hang")
    process = subprocess.Popen(model.argv("ask", "--json", "hi"), cwd=model.work, env=model.env,
                               stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    deadline = time.time() + 10
    while not model.bodies and time.time() < deadline:
        time.sleep(0.02)
    process.send_signal(signal.SIGINT)
    stdout, stderr = process.communicate(timeout=30)
    out = only_object(subprocess.CompletedProcess([], process.returncode, stdout, stderr))
    check(out["exit_code"] == 130 and out["stop_reason"] == "cancelled", "Ctrl-C", stdout + stderr)


def test_a_process_left_running_does_not_hold_stdout(stack):
    model = Model(stack, calls("bash", command="echo $$ > pid; sleep 60", wait_ms=200), says("started"))
    started = time.time()
    out = only_object(model.run("-y", "ask", "--json", "start it"))  # waits for stdout to close
    pid = int((model.work / "pid").read_text())
    try:
        os.kill(pid, 0)
        check(out["final_output"] == "started" and time.time() - started < 20, "the object comes at once", str(out))
    finally:
        os.killpg(os.getpgid(pid), signal.SIGKILL)


def terminal_run(model, answer, stderr_too):
    """Runs with a terminal on stdin (and stderr), and stdout in a pipe."""
    master, slave = pty.openpty()
    env = dict(model.env, TERM="dumb")
    process = subprocess.Popen(model.argv("--approvals", "ask", "ask", "--json", "do it"), cwd=model.work, env=env,
                               stdin=slave, stdout=subprocess.PIPE, stderr=slave if stderr_too else subprocess.PIPE,
                               start_new_session=True)
    os.close(slave)
    seen, sent, deadline = b"", False, time.time() + 30
    while process.poll() is None and time.time() < deadline:
        if select.select([master], [], [], 0.05)[0]:
            with contextlib.suppress(OSError):
                seen += os.read(master, 4096)
        if b"allow bash?" in seen and not sent:
            time.sleep(0.3)
            os.write(master, answer)
            sent = True
    if process.poll() is None:
        process.kill()
    stdout = process.stdout.read().decode()
    err = b"" if stderr_too else process.stderr.read()
    process.wait()
    os.close(master)
    return subprocess.CompletedProcess([], process.returncode, stdout, (seen + err).decode(errors="replace"))


def test_at_a_terminal_it_asks_on_stderr(stack):
    model = Model(stack, calls("bash", command="touch made.txt"), says("made"))
    run = terminal_run(model, b"1", stderr_too=True)
    out = only_object(run)
    check(out["final_output"] == "made" and (model.work / "made.txt").exists() and "allow bash?" in run.stderr,
          "an approval can be given", run.stderr)
    # Nobody would see the question, so it is not asked.
    model = Model(stack, calls("bash", command="touch made.txt"), says("made"))
    run = terminal_run(model, b"1", stderr_too=False)
    out = only_object(run)
    check(run.returncode == 1 and len(out["denied_approvals"]) == 1 and not (model.work / "made.txt").exists(),
          "with stderr hidden it is refused", run.stderr)


with contextlib.ExitStack() as stack:
    for name, test in list(globals().items()):
        if name.startswith("test_"):
            test(stack)
