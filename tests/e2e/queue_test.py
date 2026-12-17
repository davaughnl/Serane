"""Sending messages while ax works, on a terminal emulated well enough to check what is shown. argv: ax binary."""
import codecs, fcntl, http.server, json, os, pty, re, select, shutil, signal, struct, subprocess, sys, tempfile, termios
import threading, time

AX = os.path.abspath(sys.argv[1])
for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
    signal.signal(sig, signal.SIG_DFL)
ROWS, COLS = 16, 80
UP, CTRL_C, CTRL_S = "\x1b[A", "\x03", "\x13"


def check(ok, what, detail=""):
    if not ok:
        raise SystemExit(f"FAIL: {what}\n{detail}")
    print("ok:", what)


def until(cond, what, detail=lambda: "", seconds=15):
    end = time.time() + seconds
    while not cond():
        if time.time() > end:
            raise SystemExit(f"FAIL: timed out waiting for {what}\n{detail()}")
        time.sleep(0.02)


class Api:
    """Answers request i with script[i] (the last one repeats): text, [tool, input] calls, a number (an HTTP
    error), {"hang": text} to send some text and then nothing, or a function of the request that gives one."""

    def __init__(self, script):
        self.bodies, self.dropped = [], 0
        api = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a): pass

            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["content-length"])))
                api.bodies.append(body)
                step = script[min(len(api.bodies), len(script)) - 1]
                if callable(step):
                    step = step(body)
                if isinstance(step, int):
                    out = json.dumps({"type": "error", "error": {"type": "invalid_request_error", "message": "no"}}).encode()
                    self.send_response(step)
                    self.send_header("content-length", str(len(out)))
                    self.end_headers()
                    self.wfile.write(out)
                    return
                self.send_response(200)
                self.end_headers()
                hang = isinstance(step, dict)
                n = len(api.bodies)
                if hang or isinstance(step, str):
                    blocks = [({"type": "text", "text": ""}, {"type": "text_delta", "text": step["hang"] if hang else step})]
                else:
                    blocks = [({"type": "tool_use", "id": f"t{n}_{i}", "name": name, "input": {}},
                               {"type": "input_json_delta", "partial_json": json.dumps(arg)}) for i, (name, arg) in enumerate(step)]
                events = [("message_start", {"message": {"usage": {"input_tokens": 1}}})]
                for i, (block, delta) in enumerate(blocks):
                    events += [("content_block_start", {"index": i, "content_block": block}),
                               ("content_block_delta", {"index": i, "delta": delta}), ("content_block_stop", {"index": i})]
                stop = "tool_use" if isinstance(step, list) else "end_turn"
                events += [("message_delta", {"delta": {"stop_reason": stop}, "usage": {"output_tokens": 1}}), ("message_stop", {})]

                def send(evs):
                    self.wfile.write("".join(f"event: {e}\ndata: {json.dumps({'type': e, **d})}\n\n" for e, d in evs).encode())
                    self.wfile.flush()

                if not hang:
                    return send(events)
                send(events[:3])
                end = time.time() + step.get("for", 20)
                while time.time() < end:
                    if select.select([self.connection], [], [], 0.05)[0]:
                        api.dropped += 1
                        return
                send(events[3:])

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        threading.Thread(target=self.server.serve_forever, daemon=True).start()


class Screen:
    """The parts of a VT100 that ax uses. Raises on any other control code."""

    def __init__(self, rows=ROWS, cols=COLS):
        self.rows, self.cols = rows, cols
        self.grid, self.scrollback = [[" "] * cols for _ in range(rows)], []
        self.r = self.c = self.top = 0
        self.bottom, self.saved, self.wrap, self.cursor, self.rest = rows - 1, (0, 0), True, True, ""

    def down(self):
        if self.r == self.bottom:
            line = self.grid.pop(self.top)
            if self.top == 0:
                self.scrollback.append("".join(line).rstrip())
            self.grid.insert(self.bottom, [" "] * self.cols)
        elif self.r < self.rows - 1:
            self.r += 1

    def feed(self, text):
        text, self.rest = self.rest + text, ""
        i = 0
        while i < len(text):
            ch = text[i]
            if ch == "\x1b":
                m = re.compile(r"\x1b(?:\[([?0-9;]*)([A-Za-z])|([78D]))").match(text, i)
                if not m:
                    if re.fullmatch(r"\x1b(\[[?0-9;]*)?", text[i:]):
                        self.rest = text[i:]
                        return
                    raise SystemExit(f"FAIL: unexpected control code {text[i:i + 10]!r}")
                self.code(m)
                i = m.end()
                continue
            i += 1
            if ch == "\n": self.down()
            elif ch == "\r": self.c = 0
            elif ch == "\b": self.c = max(0, self.c - 1)
            else:
                if self.c >= self.cols:
                    if self.wrap:
                        self.c = 0
                        self.down()
                    else:
                        self.c = self.cols - 1
                self.grid[self.r][self.c] = ch
                self.c += 1

    def code(self, m):
        args, kind, esc = m.groups()
        if esc == "7": self.saved = (self.r, self.c)
        elif esc == "8": self.r, self.c = self.saved
        elif esc == "D": self.down()
        elif kind in "hl":
            if args == "?7": self.wrap = kind == "h"
            if args == "?25": self.cursor = kind == "h"
        elif kind == "m": pass
        else:
            n = [int(a) for a in args.split(";") if a]
            if kind == "A": self.r = max(0, self.r - n[0])
            elif kind == "H": self.r, self.c = n[0] - 1, n[1] - 1
            elif kind == "r":
                self.top, self.bottom = (n[0] - 1, n[1] - 1) if n else (0, self.rows - 1)
                self.r = self.c = 0
            elif kind == "J":
                self.grid[self.r][self.c:] = [" "] * (self.cols - min(self.c, self.cols))
                for k in range(self.r + 1, self.rows): self.grid[k] = [" "] * self.cols
            elif kind == "K": self.grid[self.r] = [" "] * self.cols
            else: raise SystemExit(f"FAIL: unexpected control code {m.group()!r}")

    def lines(self): return ["".join(l).rstrip() for l in self.grid]
    def text(self): return "\n".join(self.scrollback + self.lines())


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


class Ax:
    """ax on a terminal."""

    def __init__(self, script, *args, env=None, size=(ROWS, COLS)):
        self.api, self.screen, self.raw = Api(script), Screen(*size), ""
        full = { "PIKACHU_APPROVALS": "ask","PATH": os.environ["PATH"], "HOME": home, "TERM": "xterm-256color", "ANTHROPIC_API_KEY": "test",
                "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{self.api.server.server_port}", **(env or {})}
        self.lock = threading.Lock()
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", *size, 0, 0))
        self.before = termios.tcgetattr(slave)
        reports, report = os.pipe()
        self.leader = subprocess.Popen([sys.executable, "-c", LEADER, str(report), AX, *args], cwd=ws, env=full, stdin=slave,
                                       stdout=slave, stderr=slave, pass_fds=[report], start_new_session=True)
        os.close(report)
        self.reports = os.fdopen(reports)
        self.pid = int(self.reports.readline())
        self.fd, self.slave = master, slave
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

    def text(self):
        with self.lock:
            return self.screen.text()

    def box(self):
        with self.lock:
            return self.screen.lines()[-2:]

    def type(self, s): os.write(self.fd, s.encode())
    def wait(self, s, seconds=15): until(lambda: s in self.text(), repr(s), self.text, seconds)
    def wait_box(self, s): until(lambda: any(s in l for l in self.box()), f"{s!r} in the box", self.text)
    def requests(self, n): until(lambda: len(self.api.bodies) >= n, f"request {n}", self.text)

    def prompt(self, s):
        until(lambda: self.text().rstrip().endswith("›") and termios.tcgetattr(self.slave)[3] & termios.ICANON,
              "the prompt", self.text)
        self.type(s + "\n")

    def restored(self):
        return termios.tcgetattr(self.slave) == self.before and self.screen.cursor and self.screen.wrap and \
            (self.screen.top, self.screen.bottom) == (0, self.screen.rows - 1)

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
    return [b["text"] for b in message["content"] if b["type"] == "text"]


def own(message):
    """What the user wrote, without pikachu's notes."""
    return [t for t in texts(message) if not t.startswith("<pikachu-")]


def test_queue_during_tools():
    ax = Ax([[["bash", {"command": "sleep 1; echo one"}], ["bash", {"command": "echo two"}]], "all done", "ok"], "-y")
    ax.prompt("start")
    ax.wait_box("type to queue")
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
    check(out.index("echo two") < out.index("› also check é") < out.index("all done"), "it is shown where the model got it", out)
    ax.exit()


def test_queue_during_reply():
    ax = Ax([{"hang": "first reply", "for": 1.5}, "second reply", "third reply"])
    ax.prompt("start")
    ax.wait("first reply")
    ax.type("one\rtwo\r/usage\rthree\r")
    ax.wait_box("4 queued")
    ax.wait("third reply")
    check(own(ax.api.bodies[1]["messages"][-1]) == ["one\n\ntwo"] and own(ax.api.bodies[2]["messages"][-1]) == ["three"] and
          ax.api.dropped == 0, "after a reply, messages are the next prompt, and commands keep their place",
          str([b["messages"][-1] for b in ax.api.bodies]))
    out = ax.text()
    check(out.index("second reply") < out.index("› /usage") < out.index("\ninput ") < out.index("› three"),
          "a queued command runs between turns", out)
    ax.exit()


def test_send_now_during_reply():
    ax = Ax([{"hang": "I will use the wrong approach"}, "understood", "ok"])
    ax.prompt("start")
    ax.wait("wrong approach")
    ax.type("no, do it differently")
    start = time.time()
    ax.type(CTRL_S)
    ax.wait("understood")
    took = time.time() - start
    messages = ax.api.bodies[1]["messages"]
    check(took < 3 and ax.api.dropped == 1, f"Ctrl-S interrupts a reply ({took:.1f}s)", ax.text())
    check([m["role"] for m in messages] == ["user", "user"] and own(messages[1]) == ["no, do it differently"] and
          "I will use the wrong approach" in texts(messages[1])[0] and texts(messages[1])[0].startswith("<pikachu-note"),
          "the model is told what the user had seen", str(messages))
    ax.prompt("/show")
    ax.wait("1 › start")
    ax.exit()
    out = ax.text()
    check("› no, do it differently" in out[out.index("1 › start"):], "/show has messages sent during a turn", out)


def test_send_now_during_command():
    pid = os.path.join(ws, "pid")
    ax = Ax([[["bash", {"command": f"echo $$ > {pid}; echo started; exec sleep 30"}], ["bash", {"command": "touch skipped"}]],
             "noted", "ok"], "-y")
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
    check(took < 2 and "process 1" in first["content"] and "running" in first["content"] and "stopped waiting" in first["content"]
          and not first.get("is_error"), f"Ctrl-S leaves a command running in the background ({took:.1f}s)", str(results))
    check("Not run: the user sent a message" in second["content"] and not os.path.exists(os.path.join(ws, "skipped")) and
          own(message) == ["what is taking so long?"], "calls that haven't started don't run", str(results))
    ax.exit()


def test_stop_keeps_messages():
    ax = Ax([{"hang": "working"}, "got it", "ok"])
    ax.prompt("start")
    ax.wait("working")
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
    check(own(ax.api.bodies[1]["messages"][-1]) == ["queued one\nqueued two\ndraft!"], "which can be finished and sent",
          str(ax.api.bodies[1]["messages"][-1]))
    ax.exit()

    ax = Ax([{"hang": "working"}, "ok"])
    ax.prompt("start")
    ax.wait("working")
    ax.type("unwanted")
    ax.wait_box("› unwanted")
    ax.type(CTRL_C)
    ax.wait("[interrupted]")
    ax.wait_box("Ctrl-C clears")
    ax.type(CTRL_C)
    ax.exit()
    check(len(ax.api.bodies) == 1, "or cleared with another Ctrl-C")


def test_failed_turn():
    ax = Ax([[["bash", {"command": "sleep 1"}]], 401, "recovered"], "-y")
    ax.prompt("start")
    ax.wait_box("type to queue")
    ax.type("/usage\rlater\r")
    ax.wait_box("2 queued")
    ax.wait_box("/usage⏎later")
    check(len(ax.api.bodies) == 2, "nothing is sent by itself after an error", ax.text())
    ax.type("\x15\r")
    ax.exit()

    # One the API rejects must not make every later request fail.
    reject = lambda body: 400 if "poison" in json.dumps(body) else "fine"
    ax = Ax([[["bash", {"command": "sleep 1"}]], reject], "-y")
    ax.prompt("start")
    ax.wait_box("type to queue")
    ax.type("poison\r")
    ax.wait("Your last message was not added")
    ax.prompt("next")
    ax.wait("fine")
    check("poison" not in json.dumps(ax.api.bodies[-1]), "a message the API rejects is removed", str(ax.api.bodies[-1])[:500])
    ax.exit()


def test_approvals():
    """Nothing typed into the box may answer an approval."""
    target = os.path.join(ws, "approved")
    ax = Ax([{"hang": "thinking", "for": 1.5}, [["bash", {"command": f"touch {target}"}]], "finished", "ok"])
    ax.prompt("start")
    ax.wait("thinking")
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
    ax.type("\x15\r")
    ax.exit()
    check(own(ax.api.bodies[1]["messages"][-1]) == ["run it\n\ny\n\nyes"], "and the draft is kept")


def test_editing():
    ax = Ax([{"hang": "working", "for": 3}, "ok"])
    ax.prompt("start")
    ax.wait("working")
    ax.type("first\r")
    ax.wait_box("1 queued")
    ax.type(UP)
    ax.wait_box("› first▌")
    ax.type("\x15\x1b[200~pasted\rtext\x13\x1b[201~ end\\\rline\r")
    ax.wait_box("1 queued")
    ax.type("half")
    ax.requests(2)
    check(own(ax.api.bodies[1]["messages"][-1]) == ["pasted\ntext end\nline"], "Up takes messages back; pasted lines stay together",
          str(ax.api.bodies[1]["messages"][-1]))
    ax.wait_box("Enter sends")
    ax.wait_box("› half▌")
    ax.type(" done\r")
    ax.requests(3)
    check(own(ax.api.bodies[2]["messages"][-1]) == ["half done"], "a draft isn't lost when the turn ends")
    ax.exit()


def test_display():
    """Long output with partial lines, while the box is being typed in and resized."""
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
    shown = re.sub(r"\s", "", out[:out.index("unfinished")])
    check(re.sub(r"\s", "", "".join(lines)) in shown, "all output is kept, in order, in scrollback", out)
    check(ax.box()[1].startswith("› …") and "漢字" in ax.box()[1] and "typing" not in out[:out.index("unfinished")],
          "the draft stays in the box", out)

    with ax.lock:
        size = (ROWS - 4, COLS)
        keep = ax.screen.lines()
        ax.screen.grid = [list(l.ljust(COLS)) for l in keep[4:]]  # as terminals do: the top goes to scrollback
        ax.screen.scrollback += keep[:4]
        ax.screen.rows, ax.screen.top, ax.screen.bottom = size[0], 0, size[0] - 1
        ax.screen.r -= 4
        ax.screen.saved = (ax.screen.r, ax.screen.c)
    fcntl.ioctl(ax.fd, termios.TIOCSWINSZ, struct.pack("HHHH", *size, 0, 0))
    until(lambda: ax.screen.bottom == size[0] - 3, "the box to move", ax.text)
    ax.wait_box("▌")
    check(sum("▌" in l for l in ax.screen.lines()) == 1 and "unfinished" in ax.text(), "the box follows a resize", ax.text())
    ax.wait_box("Enter sends")
    ax.type("\x15\r")
    ax.exit()


def test_early_typing():
    """What is typed just before the box opens isn't lost."""
    ax = Ax([{"hang": "working", "for": 2}, "ok"])
    until(lambda: ax.text().rstrip().endswith("›"), "the prompt", ax.text)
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
        ax.prompt("start")
        ax.wait("working")
        ax.wait_box("▌")
        os.kill(ax.pid, sig)
        check(os.WTERMSIG(ax.reap()) == sig, f"{sig.name} still ends ax")

    ax = Ax([{"hang": "working", "for": 1}, "ok"], env={"TERM": "dumb"})
    ax.prompt("start")
    ax.wait("working")
    ax.type("typed early\n")
    ax.requests(2)
    check("\x1b[?2004h" not in ax.raw and own(ax.api.bodies[1]["messages"][-1]) == ["typed early"],
          "terminals that can't have a box work as before", ax.raw)
    ax.exit()


AGENT = r"""
import json, sys, threading
def send(m): print(json.dumps({"jsonrpc": "2.0", **m}), flush=True)
def say(text): send({"method": "session/update", "params": {"sessionId": "s", "update": {
    "sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": text}}}})
log = open(sys.argv[1], "a", buffering=1)
current = [None]
def finish(id, reason):
    if current[0] == id:
        current[0] = None
        send({"id": id, "result": {"stopReason": reason}})
for line in sys.stdin:
    m = json.loads(line)
    method = m.get("method")
    if method == "initialize": send({"id": m["id"], "result": {"protocolVersion": 1}})
    elif method == "session/new": send({"id": m["id"], "result": {"sessionId": "s"}})
    elif method == "session/cancel":
        log.write("cancel\n")
        id = current[0]
        send({"id": 900, "method": "session/request_permission", "params": {"sessionId": "s",
            "toolCall": {"toolCallId": "t", "title": "Late"}, "options": [{"optionId": "ok", "name": "Allow", "kind": "allow_once"}]}})
        threading.Timer(0.3, finish, (id, "cancelled")).start()
    elif method == "session/prompt":
        text = m["params"]["prompt"][0]["text"]
        log.write("prompt " + json.dumps(text) + "\n")
        current[0] = m["id"]
        say("heard " + text.replace("\n", "/"))
        if text == "wait": threading.Timer(1.5, finish, (m["id"], "end_turn")).start()
        elif text != "forever": finish(m["id"], "end_turn")
    elif m.get("id") == 900: log.write("answer " + m["result"]["outcome"]["outcome"] + "\n")
"""


def test_other_agents():
    log = os.path.join(work, "agent.log")
    os.makedirs(os.path.join(home, ".pikachu"), exist_ok=True)
    with open(os.path.join(home, ".pikachu", "agents.json"), "w") as f:
        json.dump({"agents": {"mock": {"command": sys.executable, "args": ["-c", AGENT, log]}}}, f)

    def logged(): return open(log).read().splitlines() if os.path.exists(log) else []

    ax = Ax([], "-a", "mock")
    ax.prompt("wait")
    ax.wait("heard wait")
    ax.type("one\rtwo\r")
    ax.wait("heard one//two")
    check(logged() == ['prompt "wait"', 'prompt "one\\n\\ntwo"'], "ax -a sends queued messages as the next prompt", str(logged()))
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
    ax.type("\x15\r")
    ax.exit()


with tempfile.TemporaryDirectory() as work:
    work = os.path.realpath(work)
    home, ws = os.path.join(work, "home"), os.path.join(work, "ws")
    os.makedirs(home)
    tests = [test_queue_during_tools, test_queue_during_reply, test_send_now_during_reply, test_send_now_during_command,
             test_stop_keeps_messages, test_failed_turn, test_approvals, test_editing, test_display, test_early_typing, test_terminal_restored,
             test_other_agents]
    for test in tests:
        if len(sys.argv) > 2 and test.__name__ not in sys.argv[2:]:
            continue
        shutil.rmtree(ws, ignore_errors=True)
        os.makedirs(ws)
        test()
print("all queue tests passed")
