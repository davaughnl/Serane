"""Sending messages while ax works, on a terminal emulated well enough to check what is shown. argv: ax binary."""
import codecs
from contextlib import ExitStack
import fcntl
import json
import os
import pty
import re
import select
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time

from mock_http import QuietHandler, serve
from terminal_test import check

AX = os.path.abspath(sys.argv[1])
for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
    signal.signal(sig, signal.SIG_DFL)
ROWS, COLS = 16, 80
UP, CTRL_C, CTRL_S = "\x1b[A", "\x03", "\x13"
CLEAR_AND_SEND = "\x15\r"

# Set by main(): the folder everything happens in, and in it the home and the workspace. `servers` closes the mocks.
work = home = ws = ""
servers = ExitStack()


def until(cond, what, detail=lambda: "", seconds=15):
    deadline = time.time() + seconds
    while not cond():
        if time.time() > deadline:
            raise SystemExit(f"FAIL: timed out waiting for {what}\n{detail()}")
        time.sleep(0.02)


# ---- The model's API

def sse(events):
    return "".join(f"event: {name}\ndata: {json.dumps({'type': name, **data})}\n\n" for name, data in events).encode()


def text_block(text):
    return {"type": "text", "text": ""}, {"type": "text_delta", "text": text}


def tool_block(ident, name, arguments):
    return ({"type": "tool_use", "id": ident, "name": name, "input": {}},
            {"type": "input_json_delta", "partial_json": json.dumps(arguments)})


def reply_events(blocks, stop):
    events = [("message_start", {"message": {"usage": {"input_tokens": 1}}})]
    for i, (block, delta) in enumerate(blocks):
        events += [("content_block_start", {"index": i, "content_block": block}),
                   ("content_block_delta", {"index": i, "delta": delta}),
                   ("content_block_stop", {"index": i})]
    return events + [("message_delta", {"delta": {"stop_reason": stop}, "usage": {"output_tokens": 1}}),
                     ("message_stop", {})]


class Api:
    """Answers request i with script[i] (the last one repeats): text, [tool, input] calls, a number (an HTTP
    error), {"hang": text} to send some text and then nothing, or a function of the request that gives one."""

    def __init__(self, script):
        self.script, self.bodies, self.dropped = script, [], 0
        api = self

        class Handler(QuietHandler):
            def do_POST(self):
                api.answer(self)

        self.url = serve(servers, Handler)

    def answer(self, handler):
        body = json.loads(handler.rfile.read(int(handler.headers["content-length"])))
        self.bodies.append(body)
        number = len(self.bodies)
        step = self.script[min(number, len(self.script)) - 1]
        if callable(step):
            step = step(body)
        if isinstance(step, int):
            self.refuse(handler, step)
            return
        handler.send_response(200)
        handler.end_headers()
        if isinstance(step, dict):
            self.hang(handler, step)
        elif isinstance(step, str):
            self.send(handler, reply_events([text_block(step)], "end_turn"))
        else:
            calls = [tool_block(f"t{number}_{i}", name, arg) for i, (name, arg) in enumerate(step)]
            self.send(handler, reply_events(calls, "tool_use"))

    def refuse(self, handler, status):
        error = {"type": "error", "error": {"type": "invalid_request_error", "message": "no"}}
        out = json.dumps(error).encode()
        handler.send_response(status)
        handler.send_header("content-length", str(len(out)))
        handler.end_headers()
        handler.wfile.write(out)

    def send(self, handler, events):
        handler.wfile.write(sse(events))
        handler.wfile.flush()

    def hang(self, handler, step):
        """Sends the start of a reply, and the rest only if the client is still there after step["for"] seconds."""
        events = reply_events([text_block(step["hang"])], "end_turn")
        self.send(handler, events[:3])
        deadline = time.time() + step.get("for", 20)
        while time.time() < deadline:
            if select.select([handler.connection], [], [], 0.05)[0]:
                self.dropped += 1
                return
        self.send(handler, events[3:])


# ---- The terminal

CONTROL = re.compile(r"\x1b(?:\[([?0-9;]*)([A-Za-z])|([78D]))")
UNFINISHED_CONTROL = re.compile(r"\x1b(\[[?0-9;]*)?")


class Screen:
    """The parts of a VT100 that ax uses. Raises on any other control code."""

    def __init__(self, rows=ROWS, cols=COLS):
        self.rows, self.cols = rows, cols
        self.grid, self.scrollback = [self.blank() for _ in range(rows)], []
        self.r = self.c = self.top = 0
        self.bottom, self.saved, self.wrap, self.cursor, self.rest = rows - 1, (0, 0), True, True, ""

    def blank(self):
        return [" "] * self.cols

    def down(self):
        if self.r == self.bottom:
            line = self.grid.pop(self.top)
            if self.top == 0:
                self.scrollback.append("".join(line).rstrip())
            self.grid.insert(self.bottom, self.blank())
        elif self.r < self.rows - 1:
            self.r += 1

    def put(self, ch):
        if ch == "\n":
            self.down()
        elif ch == "\r":
            self.c = 0
        elif ch == "\b":
            self.c = max(0, self.c - 1)
        else:
            if self.c >= self.cols:
                if self.wrap:
                    self.c = 0
                    self.down()
                else:
                    self.c = self.cols - 1
            self.grid[self.r][self.c] = ch
            self.c += 1

    def feed(self, text):
        text, self.rest = self.rest + text, ""
        i = 0
        while i < len(text):
            if text[i] != "\x1b":
                self.put(text[i])
                i += 1
                continue
            match = CONTROL.match(text, i)
            if match:
                self.code(match)
                i = match.end()
            elif UNFINISHED_CONTROL.fullmatch(text[i:]):
                self.rest = text[i:]  # the rest of it comes with the next read
                return
            else:
                raise SystemExit(f"FAIL: unexpected control code {text[i:i + 10]!r}")

    def code(self, match):
        args, kind, escape = match.groups()
        if escape == "7":
            self.saved = (self.r, self.c)
        elif escape == "8":
            self.r, self.c = self.saved
        elif escape == "D":
            self.down()
        elif kind in "hl":
            self.mode(args, kind == "h")
        elif kind != "m":
            handler = {"A": self.up, "H": self.move, "r": self.region, "J": self.erase_below, "K": self.erase_line}
            if kind not in handler:
                raise SystemExit(f"FAIL: unexpected control code {match.group()!r}")
            handler[kind]([int(a) for a in args.split(";") if a])

    def mode(self, which, on):
        if which == "?7":
            self.wrap = on
        if which == "?25":
            self.cursor = on

    def up(self, n):
        self.r = max(0, self.r - n[0])

    def move(self, n):
        self.r, self.c = n[0] - 1, n[1] - 1

    def region(self, n):
        self.top, self.bottom = (n[0] - 1, n[1] - 1) if n else (0, self.rows - 1)
        self.r = self.c = 0

    def erase_below(self, n):
        self.grid[self.r][self.c:] = [" "] * (self.cols - min(self.c, self.cols))
        for row in range(self.r + 1, self.rows):
            self.grid[row] = self.blank()

    def erase_line(self, n):
        start = 0 if n == [2] else min(self.c, self.cols)  # CSI K erases from the cursor, CSI 2K the line
        self.grid[self.r][start:] = [" "] * (self.cols - start)

    def shrink(self, by):
        """Loses rows as terminals do: the top goes to scrollback."""
        lines = self.lines()
        self.grid = [list(line.ljust(self.cols)) for line in lines[by:]]
        self.scrollback += lines[:by]
        self.rows -= by
        self.top, self.bottom = 0, self.rows - 1
        self.r -= by
        self.saved = (self.r, self.c)

    def lines(self):
        return ["".join(row).rstrip() for row in self.grid]

    def text(self):
        return "\n".join(self.scrollback + self.lines())


# Keeps the terminal open after ax exits: macOS takes it away when the session's first process ends.
LEADER = """
import fcntl, os, signal, sys, termios
fcntl.ioctl(0, termios.TIOCSCTTY, 0)
pid = os.fork()
if pid == 0: os.execv(sys.argv[2], sys.argv[2:])
for sig in (signal.SIGINT, signal.SIGTTOU): signal.signal(sig, signal.SIG_IGN)
report = int(sys.argv[1])
os.write(report, f"{pid}\\n".encode())
os.write(report, f"{os.waitpid(pid, 0)[1]}\\n".encode())
signal.pause()
"""


def set_size(fd, rows, cols):
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))


class Ax:
    """ax on a terminal."""

    def __init__(self, script, *args, env=None, size=(ROWS, COLS)):
        self.api, self.screen, self.raw = Api(script), Screen(*size), ""
        self.lock = threading.Lock()
        self.fd, self.slave = pty.openpty()
        set_size(self.slave, *size)
        self.before = termios.tcgetattr(self.slave)
        environment = {"SERANE_APPROVALS": "ask", "PATH": os.environ["PATH"], "HOME": home, "TERM": "xterm-256color",
                       "ANTHROPIC_API_KEY": "test", "ANTHROPIC_BASE_URL": self.api.url, **(env or {})}
        reports, report = os.pipe()
        self.leader = subprocess.Popen([sys.executable, "-c", LEADER, str(report), AX, *args], cwd=ws,
                                       env=environment, stdin=self.slave, stdout=self.slave, stderr=self.slave,
                                       pass_fds=[report], start_new_session=True)
        os.close(report)
        self.reports = os.fdopen(reports)
        self.pid = int(self.reports.readline())
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        decoder = codecs.getincrementaldecoder("utf-8")()
        while True:
            try:
                data = os.read(self.fd, 65536)
            except OSError:
                return
            if not data:
                return
            with self.lock:
                text = decoder.decode(data)
                self.raw += text
                self.screen.feed(text)

    # What is shown.

    def text(self):
        with self.lock:
            return self.screen.text()

    def box(self):
        with self.lock:
            return self.screen.lines()[-2:]

    def at_prompt(self):
        return self.text().rstrip().endswith("›")

    # What the user does, and waiting for what it leads to.

    def type(self, keys):
        os.write(self.fd, keys.encode())

    def wait(self, shown, seconds=15):
        until(lambda: shown in self.text(), repr(shown), self.text, seconds)

    def wait_box(self, shown):
        until(lambda: any(shown in line for line in self.box()), f"{shown!r} in the box", self.text)

    def requests(self, count):
        until(lambda: len(self.api.bodies) >= count, f"request {count}", self.text)

    def prompt(self, line):
        # The idle prompt reads keys itself, to keep the draft, so it doesn't echo; without that it is a whole line.
        def ready():
            flags = termios.tcgetattr(self.slave)[3]
            return self.at_prompt() and bool(flags & termios.ICANON) == bool(flags & termios.ECHO)

        until(ready, "the prompt", self.text)
        self.type(line + "\n")

    def begin(self, shown):
        """Starts a turn, and waits until it shows this."""
        self.prompt("start")
        self.wait(shown)

    def begin_command(self):
        """Starts a turn whose first step is a command, and waits for the box."""
        self.prompt("start")
        self.wait_box("type to queue")

    # What the model was sent.

    def last_message(self, request):
        return self.api.bodies[request]["messages"][-1]

    def said(self, request):
        return own(self.last_message(request))

    # Leaving.

    def restored(self):
        now = termios.tcgetattr(self.slave)
        if sys.platform == "darwin":
            now[3] &= ~0x20000000  # PENDIN: the kernel's own note that input typed raw awaits reading, not a setting
        return (now == self.before and self.screen.cursor and self.screen.wrap and
                (self.screen.top, self.screen.bottom) == (0, self.screen.rows - 1))

    def exit(self):
        self.prompt("/exit")
        return self.reap()

    def reap(self):
        until(lambda: select.select([self.reports], [], [], 0)[0], "ax to exit", self.text)
        status = int(self.reports.readline())
        time.sleep(0.1)
        check(self.restored(), "the terminal is back as it was", repr(termios.tcgetattr(self.slave)[:4]) + self.text())
        self.leader.kill()
        self.leader.wait()
        return status


def texts(message):
    return [block["text"] for block in message["content"] if block["type"] == "text"]


def own(message):
    """What the user wrote, without serane's notes."""
    return [t for t in texts(message) if not t.startswith("<serane-")]


def bash(command):
    return ["bash", {"command": command}]


# ---- What is tested

def test_queue_during_tools():
    ax = Ax([[bash("sleep 1; echo one"), bash("echo two")], "all done", "ok"], "-y")
    ax.begin_command()
    ax.type("also check é")
    ax.wait_box("› also check é")
    ax.type("x\x7f\r")
    ax.wait_box("1 queued")
    ax.wait("all done")
    results, message = ax.api.bodies[1]["messages"][-2:]
    check([b["type"] for b in results["content"]] == ["tool_result"] * 2 and "two" in str(results) and
          message["role"] == "user" and own(message) == ["also check é"] and len(ax.api.bodies) == 2,
          "a queued message goes after all the tool results, in the same turn", str(ax.api.bodies[1]["messages"]))
    out = ax.text()
    check(out.index("echo two") < out.index("› also check é") < out.index("all done"),
          "it is shown where the model got it", out)
    ax.exit()


def test_queue_during_reply():
    ax = Ax([{"hang": "first reply", "for": 1.5}, "second reply", "third reply"])
    ax.begin("first reply")
    ax.type("one\rtwo\r/usage\rthree\r")
    ax.wait_box("4 queued")
    ax.wait("third reply")
    check(ax.said(1) == ["one\n\ntwo"] and ax.said(2) == ["three"] and ax.api.dropped == 0,
          "after a reply, messages are the next prompt, and commands keep their place",
          str([b["messages"][-1] for b in ax.api.bodies]))
    out = ax.text()
    check(out.index("second reply") < out.index("› /usage") < out.index("\ninput ") < out.index("› three"),
          "a queued command runs between turns", out)
    ax.exit()


def test_send_now_during_reply():
    ax = Ax([{"hang": "I will use the wrong approach"}, "understood", "ok"])
    ax.begin("wrong approach")
    ax.type("no, do it differently")
    start = time.time()
    ax.type(CTRL_S)
    ax.wait("understood")
    took = time.time() - start
    messages = ax.api.bodies[1]["messages"]
    check(took < 3 and ax.api.dropped == 1, f"Ctrl-S interrupts a reply ({took:.1f}s)", ax.text())
    check([m["role"] for m in messages] == ["user", "user"] and own(messages[1]) == ["no, do it differently"] and
          "I will use the wrong approach" in texts(messages[1])[0] and texts(messages[1])[0].startswith("<serane-note"),
          "the model is told what the user had seen", str(messages))
    ax.prompt("/show")
    ax.wait("1 › start")
    ax.exit()
    out = ax.text()
    check("› no, do it differently" in out[out.index("1 › start"):], "/show has messages sent during a turn", out)


def test_send_now_during_command():
    pid = os.path.join(ws, "pid")
    skipped = os.path.join(ws, "skipped")
    ax = Ax([[bash(f"echo $$ > {pid}; echo started; exec sleep 30"), bash("touch skipped")], "noted", "ok"], "-y")
    ax.prompt("start")
    until(lambda: os.path.exists(pid) and open(pid).read().strip(), "the command")
    ax.type("what is taking so long?\r")
    ax.wait_box("1 queued")
    start = time.time()
    ax.type(CTRL_S)
    ax.wait("noted")
    took = time.time() - start
    results, message = ax.api.bodies[1]["messages"][-2:]
    first, second = results["content"]
    os.kill(int(open(pid).read()), 0)  # raises if it has been killed
    left_running = all(part in first["content"] for part in ("process 1", "running", "stopped waiting"))
    check(took < 2 and left_running and not first.get("is_error"),
          f"Ctrl-S leaves a command running in the background ({took:.1f}s)", str(results))
    check("Not run: the user sent a message" in second["content"] and not os.path.exists(skipped) and
          own(message) == ["what is taking so long?"], "calls that haven't started don't run", str(results))
    ax.exit()


def test_stop_keeps_messages():
    ax = Ax([{"hang": "working"}, "got it", "ok"])
    ax.begin("working")
    ax.type("queued one\rqueued two\r")
    ax.wait_box("2 queued")
    ax.type("draft")
    ax.wait_box("› draft")
    ax.type(CTRL_C)
    ax.wait("[interrupted]")
    ax.wait_box("queued one⏎queued two⏎draft")
    time.sleep(0.3)
    check(len(ax.api.bodies) == 1, "Ctrl-C sends nothing, and puts what was queued back in the box", ax.text())
    ax.type("!\r")
    ax.wait("got it")
    check(ax.said(1) == ["queued one\nqueued two\ndraft!"], "which can be finished and sent", str(ax.last_message(1)))
    ax.exit()


def test_stop_twice_clears():
    ax = Ax([{"hang": "working"}, "ok"])
    ax.begin("working")
    ax.type("unwanted")
    ax.wait_box("› unwanted")
    ax.type(CTRL_C)
    ax.wait("[interrupted]")
    ax.wait_box("Ctrl-C clears")
    ax.type(CTRL_C)
    ax.exit()
    check(len(ax.api.bodies) == 1, "or cleared with another Ctrl-C")


def test_failed_turn():
    ax = Ax([[bash("sleep 1")], 401, "recovered"], "-y")
    ax.begin_command()
    ax.type("/usage\rlater\r")
    ax.wait_box("2 queued")
    ax.wait_box("/usage⏎later")
    check(len(ax.api.bodies) == 2, "nothing is sent by itself after an error", ax.text())
    ax.type(CLEAR_AND_SEND)
    ax.exit()


def test_rejected_message():
    """One the API rejects must not make every later request fail."""
    def reject(body):
        return 400 if "poison" in json.dumps(body) else "fine"

    ax = Ax([[bash("sleep 1")], reject], "-y")
    ax.begin_command()
    ax.type("poison\r")
    ax.wait("Your last message was not added")
    ax.prompt("next")
    ax.wait("fine")
    check("poison" not in json.dumps(ax.api.bodies[-1]), "a message the API rejects is removed",
          str(ax.api.bodies[-1])[:500])
    ax.exit()


def test_approvals():
    """Nothing typed into the box may answer an approval."""
    target = os.path.join(ws, "approved")
    ax = Ax([{"hang": "thinking", "for": 1.5}, [bash(f"touch {target}")], "finished", "ok"])
    ax.begin("thinking")
    ax.type("run it\ry\ryes\ra")  # queued, queued and a draft; the first two become the next prompt
    ax.wait("or type what to do instead:")
    time.sleep(0.3)
    check(not os.path.exists(target) and "type to queue" not in "".join(ax.box()),
          "the box is closed for approvals, and can't answer them", ax.text())
    ax.type("\x1b[B\x1b[A")  # down and back up to "Yes"
    time.sleep(0.2)
    check(not os.path.exists(target), "moving through the answers doesn't answer", ax.text())
    ax.type("\n")
    ax.wait("finished")
    check(os.path.exists(target), "Enter chooses the highlighted answer", ax.text())
    ax.wait_box("› a")
    ax.type(CLEAR_AND_SEND)
    ax.exit()
    check(ax.said(1) == ["run it\n\ny\n\nyes"], "and the draft is kept")


def test_editing():
    ax = Ax([{"hang": "working", "for": 3}, "ok"])
    ax.begin("working")
    ax.type("first\r")
    ax.wait_box("1 queued")
    ax.type(UP)
    ax.wait_box("› first▌")
    ax.type("\x15\x1b[200~pasted\rtext\x13\x1b[201~ end\\\rline\r")
    ax.wait_box("1 queued")
    ax.type("half")
    ax.requests(2)
    check(ax.said(1) == ["pasted\ntext end\nline"], "Up takes messages back; pasted lines stay together",
          str(ax.last_message(1)))
    ax.wait_box("Enter sends")
    ax.wait_box("› half▌")
    ax.type(" done\r")
    ax.requests(3)
    check(ax.said(2) == ["half done"], "a draft isn't lost when the turn ends")
    ax.exit()


def resize(ax, rows_lost):
    with ax.lock:
        ax.screen.shrink(rows_lost)
    set_size(ax.fd, ax.screen.rows, ax.screen.cols)
    until(lambda: ax.screen.bottom == ax.screen.rows - 3, "the box to move", ax.text)


def test_display():
    """Long output with partial lines, while the box is being typed in and resized."""
    def squeezed(text):
        return re.sub(r"\s", "", text)

    lines = [f"line {i} " + "word " * (i % 23) for i in range(120)]
    ax = Ax([{"hang": "\n".join(lines) + "\nunfinished", "for": 2}, "ok"])
    ax.prompt("start")
    ax.wait_box("▌")
    for ch in "typing while it streams ünï 漢字 " * 4:
        ax.type(ch)
        time.sleep(0.002)
    ax.wait("unfinished")
    ax.wait_box("▌")
    out = ax.text()
    reply = out[:out.index("unfinished")]
    check(squeezed("".join(lines)) in squeezed(reply), "all output is kept, in order, in scrollback", out)
    draft = ax.box()[1]
    check(draft.startswith("› …") and "漢字" in draft and "typing" not in reply, "the draft stays in the box", out)

    resize(ax, 4)
    ax.wait_box("▌")
    check(sum("▌" in line for line in ax.screen.lines()) == 1 and "unfinished" in ax.text(), "the box follows a resize",
          ax.text())
    ax.wait_box("Enter sends")
    ax.type(CLEAR_AND_SEND)
    ax.exit()


def test_early_typing():
    """What is typed just before the box opens isn't lost."""
    ax = Ax([{"hang": "working", "for": 2}, "ok"])
    until(ax.at_prompt, "the prompt", ax.text)
    ax.type("start\n")
    time.sleep(0.02)  # so it isn't taken for a paste
    ax.type("early ")
    ax.wait("working")
    ax.type("bird\r")
    ax.requests(2)
    got = [own(b["messages"][-1]) for b in ax.api.bodies]
    check(got == [["start"], ["early bird"]], "early typing is kept", str(got) + ax.text())
    ax.exit()


def test_terminal_restored():
    for sig in (signal.SIGTERM, signal.SIGHUP):
        ax = Ax([{"hang": "working"}])
        ax.begin("working")
        ax.wait_box("▌")
        os.kill(ax.pid, sig)
        check(os.WTERMSIG(ax.reap()) == sig, f"{sig.name} still ends ax")


def test_dumb_terminal():
    ax = Ax([{"hang": "working", "for": 1}, "ok"], env={"TERM": "dumb"})
    ax.begin("working")
    ax.type("typed early\n")
    ax.requests(2)
    check("\x1b[?2004h" not in ax.raw and ax.said(1) == ["typed early"],
          "terminals that can't have a box work as before", ax.raw)
    ax.exit()


# An ACP agent that says what it heard. "wait" takes a while and "forever" only ends when cancelled.
AGENT = r"""
import json, sys, threading

log = open(sys.argv[1], "a", buffering=1)
current = [None]

def send(**m): print(json.dumps({"jsonrpc": "2.0", **m}), flush=True)

def finish(id, reason):
    if current[0] == id:
        current[0] = None
        send(id=id, result={"stopReason": reason})

def cancel(m):
    log.write("cancel\n")
    send(id=900, method="session/request_permission", params={"sessionId": "s",
         "toolCall": {"toolCallId": "t", "title": "Late"},
         "options": [{"optionId": "ok", "name": "Allow", "kind": "allow_once"}]})
    threading.Timer(0.3, finish, (current[0], "cancelled")).start()

def prompt(m):
    text = m["params"]["prompt"][0]["text"]
    log.write("prompt " + json.dumps(text) + "\n")
    current[0] = m["id"]
    send(method="session/update", params={"sessionId": "s", "update": {"sessionUpdate": "agent_message_chunk",
         "content": {"type": "text", "text": "heard " + text.replace("\n", "/")}}})
    if text == "wait": threading.Timer(1.5, finish, (m["id"], "end_turn")).start()
    elif text != "forever": finish(m["id"], "end_turn")

handlers = {"initialize": lambda m: send(id=m["id"], result={"protocolVersion": 1}),
            "session/new": lambda m: send(id=m["id"], result={"sessionId": "s"}),
            "session/cancel": cancel, "session/prompt": prompt}
for line in sys.stdin:
    m = json.loads(line)
    if m.get("method") in handlers: handlers[m["method"]](m)
    elif m.get("id") == 900: log.write("answer " + m["result"]["outcome"]["outcome"] + "\n")
"""


def test_other_agents():
    log = os.path.join(work, "agent.log")
    os.makedirs(os.path.join(home, ".serane"), exist_ok=True)
    with open(os.path.join(home, ".serane", "agents.json"), "w") as f:
        json.dump({"agents": {"mock": {"command": sys.executable, "args": ["-c", AGENT, log]}}}, f)

    def logged():
        return open(log).read().splitlines() if os.path.exists(log) else []

    ax = Ax([], "-a", "mock")
    ax.prompt("wait")
    ax.wait("heard wait")
    ax.type("one\rtwo\r")
    ax.wait("heard one//two")
    check(logged() == ['prompt "wait"', 'prompt "one\\n\\ntwo"'],
          "serane -a sends queued messages as the next prompt", str(logged()))
    ax.prompt("forever")
    ax.wait("heard forever")
    ax.type("stop that" + CTRL_S)
    ax.wait("heard stop that")
    check(logged()[2:] == ['prompt "forever"', "cancel", "answer cancelled", 'prompt "stop that"'],
          "Ctrl-S cancels the turn first, and nothing is approved after that", str(logged()))
    ax.prompt("forever")
    until(lambda: logged()[-1] == 'prompt "forever"', "the prompt")
    ax.type("keep me\r")
    ax.wait_box("1 queued")
    ax.type(CTRL_C)
    ax.wait_box("› keep me▌")
    check(logged()[-1] != 'prompt "keep me"', "Ctrl-C sends nothing", str(logged()))
    ax.type(CLEAR_AND_SEND)
    ax.exit()


TESTS = [test_queue_during_tools, test_queue_during_reply, test_send_now_during_reply, test_send_now_during_command,
         test_stop_keeps_messages, test_stop_twice_clears, test_failed_turn, test_rejected_message, test_approvals,
         test_editing, test_display, test_early_typing, test_terminal_restored, test_dumb_terminal, test_other_agents]


def main(names):
    """Runs every test, or only those named."""
    global work, home, ws
    with tempfile.TemporaryDirectory() as folder, servers:
        work = os.path.realpath(folder)
        home, ws = os.path.join(work, "home"), os.path.join(work, "ws")
        os.makedirs(home)
        for test in TESTS:
            if names and test.__name__ not in names:
                continue
            shutil.rmtree(ws, ignore_errors=True)
            os.makedirs(ws)
            test()
    print("all queue tests passed")


main(sys.argv[2:])
