"""What serane tells the terminal about itself (OSC 7501 and OSC 7577), in a terminal that says it is Rex.
argv: serane binary."""
import base64, hashlib, json, os, re, signal, sys, tempfile

from terminal_test import SERANE, Api, Terminal, check, until

TOKEN = "test-token-0123456789abcdef"
REX = {"TERM_PROGRAM": "rex", "REX_BLOCK": "block-1", "OSC7577_TOKEN": TOKEN}
WHAT = "text"  # the interface under test, as named in each check


def fields(body):
    return dict(part.split("=", 1) for part in body.split(":"))


def decoded(value):
    return base64.b64decode(value).decode()


def osc(terminal, number):
    """The bodies of the reports of one kind, in the order they were written."""
    pattern = rb"\x1b\]" + str(number).encode() + rb";([^\x1b]*)\x1b\\"
    return [m[1].decode() for m in re.finditer(pattern, terminal.raw)]


class Session:
    """serane on a terminal that keeps what it is told."""

    def __init__(self, api, ws, home, rex=True, plain=True, args=()):
        env = None
        if rex:
            env = {**REX, "ANTHROPIC_API_KEY": "test", "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{api.server.server_port}"}
        self.t = Terminal(api, ws, home, plain=plain, env=env, args=args)

    def statuses(self):
        """[state, kind, message] of each report."""
        reports = map(fields, osc(self.t, 7501))
        return [[p["state"], p.get("kind", ""), decoded(p.get("msg", ""))] for p in reports]

    def resumes(self):
        """The command and folder of each report, or None for one that takes it back."""
        out = []
        for report in osc(self.t, 7577):
            body, mac = report.rsplit(":mac=", 1)
            if hashlib.sha256(f"{body}:{TOKEN}".encode()).hexdigest() != mac:
                raise SystemExit("FAIL: a resume report with a wrong hash")
            p = fields(body)
            if p["pid"] != str(self.t.pid):
                raise SystemExit("FAIL: a resume report for another process")
            out.append(None if "clear" in p else ([decoded(a) for a in p["argv"].split(",")], decoded(p["cwd"])))
        return out

    def state(self):
        """The latest state reported."""
        return self.statuses()[-1][0]

    def wait(self, condition, what):
        until(condition, what, pump=self.t.pump)

    def ready(self):
        return b"\xe2\x80\xba" in self.t.raw

    def settle(self, seconds=0.3):
        self.t.pump(seconds)

    def type(self, text):
        self.t.send(text)

    def end(self, what):
        self.wait(self.t.exited, what)


def folders(tmp, name):
    ws, home = os.path.join(tmp, name, "ws"), os.path.join(tmp, name, "home")
    os.makedirs(ws), os.makedirs(home)
    return ws, home


def first_turn(api, ws, home):
    """A turn that asks for approval. Returns the command it says would resume it."""
    s = Session(api, ws, home, plain=False, args=("--no-wake",))
    s.wait(lambda: s.ready() and s.statuses(), f"the {WHAT} interface")
    check(s.statuses() == [["idle", "", ""]] and not s.resumes(), f"{WHAT}: idle, with nothing to resume yet",
          str(s.statuses()))
    s.type("make a file\r")
    s.wait(lambda: any(state == "blocked" for state, _, _ in s.statuses()), "the approval")
    seen = s.statuses()
    check(seen[1][0] == "working" and seen[-1][1] == "permission" and seen[-1][2].startswith("Allow bash echo"),
          f"{WHAT}: working, then blocked on an approval", str(seen))
    check(len(s.resumes()) == 1, f"{WHAT}: how to resume is known during the first turn", str(s.resumes()))
    s.settle(1.0)
    s.type("y")
    s.wait(lambda: s.state() == "done", "the end of the turn")
    check(s.statuses()[-2][0] == "working" and s.statuses()[-1][2] == "Made it.", f"{WHAT}: done, with the reply",
          str(s.statuses()))
    with open(os.path.join(ws, "made")) as f:
        check(f.read() == "[]\nblock-1\n", f"{WHAT}: commands don't get the token, but know their pane")
    argv, cwd = s.resumes()[0]
    check(argv[:2] == [SERANE, "--session"] and argv[3:] == ["--approvals", "ask"] and cwd == ws,
          f"{WHAT}: the resume command", str(argv))

    # The terminal goes away: what it knows has to stay.
    os.kill(s.t.pid, signal.SIGHUP)
    s.end("serane to end")
    check(None not in s.resumes(), f"{WHAT}: a terminal that closes keeps the resume command", str(s.resumes()))
    return argv, cwd


def resumed_turn(api, argv, cwd, home):
    """As the terminal would after a restart, except that the user has sudo on this time."""
    s = Session(api, cwd, home, plain=False, args=(*argv[1:3], "--sudo"))
    s.wait(lambda: s.ready() and s.resumes(), "the resumed session")
    check(s.resumes()[0][0] == [*argv[:3], "--approvals", "auto"], f"{WHAT}: resumed, and sudo isn't reported",
          str(s.resumes()))
    s.type("and again\r")
    s.wait(lambda: any(state == "done" for state, _, _ in s.statuses()), "the next turn")
    check("make a file" in json.dumps(api.bodies[-1]["messages"]), f"{WHAT}: it has the conversation")
    s.settle()
    s.type("/clear\r")
    s.wait(lambda: s.resumes()[-1] is None, "/clear")
    s.type("start over\r")
    s.wait(lambda: s.resumes()[-1] is not None, "the new conversation")
    check(s.resumes()[-1][0][2] != argv[2], f"{WHAT}: after /clear, the new conversation is reported")
    s.wait(lambda: s.state() == "done", "its turn")
    s.settle()
    s.type("/exit\r")
    s.end("serane to exit")
    s.settle()
    check(s.resumes()[-1] is None and s.state() == "clear", f"{WHAT}: quitting takes everything back",
          str(s.statuses()[-2:]))
    check(TOKEN.encode() not in s.t.raw, f"{WHAT}: the token is never sent")


def other_terminal(api, ws, home):
    s = Session(api, ws, home, rex=False)
    s.wait(s.ready, "another terminal")
    s.type("hello\r")
    n = len(api.bodies)
    s.wait(lambda: len(api.bodies) > n or b"Made it" in s.t.raw, "a reply")
    s.settle()
    check(not s.statuses() and not s.resumes(), f"{WHAT}: another terminal is told nothing")
    os.kill(s.t.pid, signal.SIGKILL), os.waitpid(s.t.pid, 0)


def session(tmp):
    ws, home = folders(tmp, WHAT)
    ws = os.path.realpath(ws)
    command = "echo \"[$OSC7577_TOKEN]\" > made; echo $REX_BLOCK >> made"
    api = Api([[["bash", {"command": command}]], "# Made it.\nAnd more."])
    argv, cwd = first_turn(api, ws, home)
    resumed_turn(api, argv, cwd, home)
    other_terminal(api, ws, home)


def one_shot(tmp):
    ws, home = folders(tmp, "one")
    s = Session(Api(["Hi."]), ws, home, args=("say hi",))
    s.end("the single prompt")
    s.settle()
    check([state for state, _, _ in s.statuses()] == ["working", "done"] and not s.resumes(),
          "a single prompt leaves that it is done, and nothing to resume", str(s.statuses()))


with tempfile.TemporaryDirectory() as tmp:
    session(tmp)
    one_shot(tmp)
