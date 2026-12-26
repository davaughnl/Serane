"""plugins/rex: /pane, /diff and the tools for the model, with a stand-in for the rex command that runs what it is asked to.
argv: serane binary."""
import json, os, pathlib, shutil, signal, subprocess, sys, tempfile

from terminal_test import Api, Terminal, check, until

# Logs each call. A pane is a detached process whose output goes to a file beside this script.
FAKE = r'''#!/usr/bin/python3
import json, os, signal, subprocess, sys
d = os.path.dirname(os.path.abspath(__file__))
args = [a for a in sys.argv[1:] if not a.startswith(("--timeout", "--color"))]
with open(d + "/calls", "a") as f: f.write(json.dumps(args) + "\n")

def pid(pane):
    try: return int(open(f"{d}/{pane}.pid").read())
    except OSError: return 0

def alive(pane):
    if not pid(pane): return False
    return bool(subprocess.run(["/bin/ps", "-o", "stat=", "-p", str(pid(pane))], capture_output=True, text=True).stdout.strip(" \nZ+"))

def split():
    if os.path.exists(d + "/broken"): sys.exit("no such block")
    pane = "pane-%d" % (1 + len([f for f in os.listdir(d) if f.endswith(".pid")]))
    argv = args[args.index("--") + 1:]
    if argv[0] == "less": argv = ["/bin/sh", "-c", 'cat "$1"; exec sleep 60', "sh", argv[-1]]
    p = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=open(f"{d}/{pane}.out", "wb"), stderr=subprocess.DEVNULL, start_new_session=True)
    open(f"{d}/{pane}.pid", "w").write(str(p.pid))
    print(json.dumps({"anchor_id": "own", "block_ids": [pane], "split_ids": ["split-1"]}))

if args[0] == "split": split()
elif args[:2] == ["block", "inspect"]: sys.exit(0 if alive(args[2]) else 1)
elif args[:2] == ["block", "close"] and alive(args[2]): os.kill(pid(args[2]), signal.SIGTERM)
'''


PLUGIN = pathlib.Path(__file__).resolve().parents[2] / "plugins/rex"
PATH = os.pathsep.join([os.path.dirname(sys.executable), "/usr/bin", "/bin"])
PROMPT = b"\xe2\x80\xba"


def shipped():
    return sorted(p.name for p in PLUGIN.iterdir() if p.name != "__pycache__")


class Rex:
    """The stand-in, and what it has been asked and shown."""

    def __init__(self, folder):
        self.dir = pathlib.Path(folder)
        self.dir.mkdir()
        (self.dir / "rex").write_text(FAKE)
        (self.dir / "rex").chmod(0o755)

    def read(self, name):
        try: return (self.dir / name).read_text()
        except OSError: return ""

    def calls(self, *start):
        calls = map(json.loads, self.read("calls").splitlines())
        return [c for c in calls if c[:len(start)] == list(start)]

    def out(self, n): return self.read(f"pane-{n}.out")

    def alive(self, n):
        pid = (self.dir / f"pane-{n}.pid").read_text()
        return bool(subprocess.run(["/bin/ps", "-o", "stat=", "-p", pid], capture_output=True, text=True).stdout.strip(" \nZ+"))


class Session:
    """A project, a home with the plugin installed, a Rex, and serane on a terminal once started."""

    def __init__(self, root):
        self.ws, self.home = root / "ws", root / "home"
        self.ws.mkdir(parents=True)
        self.home.mkdir()
        self.installed = self.home / ".serane/plugins/rex"
        shutil.copytree(PLUGIN, self.installed, ignore=shutil.ignore_patterns("__pycache__"))
        self.rex = Rex(root / "rex-bin")

    def start(self, api, env, **options):
        self.api = api
        env = {"ANTHROPIC_API_KEY": "test", "REX_BLOCK": "own", "REX_BIN_DIR": str(self.rex.dir), "PATH": PATH, **env}
        self.t = Terminal(api, str(self.ws), str(self.home), env=env, mcp=True, **options)
        self.wait(lambda: PROMPT in self.t.raw, "the interface")

    def wait(self, ready, what):
        until(ready, what, pump=self.t.pump)

    def see(self, text, what):
        self.wait(lambda: text in self.t.raw, what)

    def say(self, text, replies=0):
        """Types a line and waits for the model to have been asked `replies` more times."""
        wanted = len(self.api.bodies) + replies
        self.t.send(text + "\r")
        self.wait(lambda: len(self.api.bodies) >= wanted, text)
        self.t.pump(0.6)

    def kill(self):
        os.kill(self.t.pid, signal.SIGKILL)
        os.waitpid(self.t.pid, 0)


def make_changes(ws):
    """A commit, then a change holding terminal control characters and a new file."""
    def git(*args):
        subprocess.run(["git", "-C", str(ws), "-c", "user.name=t", "-c", "user.email=t@t", *args], check=True, capture_output=True)

    git("init", "-q")
    (ws / "a.txt").write_text("old line\n")
    git("add", ".")
    git("commit", "-qm", "x")
    (ws / "a.txt").write_text("new \x1b]0;title\x07line\n")
    (ws / "fresh.txt").write_text("a new file\n")


def script():
    """The model's replies: two processes started for the user, then panes opened by the model itself."""
    server = "for i in $(seq 1 400); do echo tick $i; sleep 0.1; done"
    start = lambda command: [["bash", {"command": command, "wait_ms": 200}]]
    tool = lambda name, **args: [["mcp", {"action": "call", "tool": "mcp__rex__" + name, "input": args}]]
    return [start(server), "One.",
            start("echo second; sleep 1; printf unfinished; exit 3"), "Two.",
            [["mcp", {"action": "describe", "tool": "mcp__rex__open_pane"}]], tool("open_pane", show="process", id=2),
            tool("open_pane", show="diff"), tool("close_pane", show="process", id=9), "Shown."]


def check_process_pane(s, what):
    rex = s.rex
    s.say("/pane")
    s.see(b"there is no process to show", "that there is nothing to show")
    s.say("start it", 2)
    check(not rex.calls(), f"{what}: no pane opens by itself", str(rex.calls()))
    s.say("/pane 1")
    s.wait(lambda: "tick 5\n" in rex.out(1), "the log")
    split = rex.calls("split")[0]
    check({"--block=own", "--split=below", "--focus=false", "--shell=none"} <= set(split) and "tick 1\n" in rex.out(1),
          f"{what}: a process's whole output, below and without the keyboard", str(split) + rex.out(1))
    enough = len(rex.out(1)) + 20
    s.wait(lambda: len(rex.out(1)) > enough, "more of it")
    check(True, f"{what}: it goes on as the process does")
    s.say("/pane 1")
    s.wait(lambda: rex.calls("block", "focus", "pane-1"), "the pane to get the keyboard")
    check(len(rex.calls("split")) == 1, f"{what}: one that is open is shown, not opened again")


def check_second_pane(s, what):
    rex = s.rex
    s.say("start another", 2)
    s.say("/pane")
    s.wait(lambda: "ended with exit code 3" in rex.out(2), "the end")
    split = rex.calls("split")[1]
    check("--block=pane-1" in split and "--split=right" in split, f"{what}: the newest one, beside the first",
          str(rex.calls("split")))
    shown = rex.out(2)
    check(shown.index("second\n") < shown.index("unfinished\n") < shown.index("[ended") and rex.alive(2),
          f"{what}: how it ended is shown after all it wrote, and stays", rex.out(2))
    s.say("/pane close 2")
    s.wait(lambda: not rex.alive(2), "the pane to close")
    check(rex.alive(1), f"{what}: only that one closes")


def check_diff(s, what):
    rex = s.rex
    s.say("/diff")
    s.wait(lambda: "a new file" in rex.out(3), "the diff")
    diff, split = rex.out(3), rex.calls("split")[2]
    check("--focus=true" in split and "--block=own" in split and "-old line" in diff and "+new" in diff,
          f"{what}: /diff shows the changes and new files", diff)
    check("\x1b]" not in diff and "\x07" not in diff, f"{what}: control characters in files aren't sent to the terminal",
          repr(diff))
    s.say("/diff")
    s.wait(lambda: "a new file" in rex.out(4) and not rex.alive(3), "the next diff to replace it")
    check(True, f"{what}: the next one replaces it")


def check_stop_and_failure(s, what):
    rex = s.rex
    s.say("/stop 1")
    s.wait(lambda: "[stopped]" in rex.out(1), "the stop")
    check(rex.alive(1), f"{what}: /stop is shown in the pane")
    (rex.dir / "broken").touch()
    s.say("/pane 2")
    s.wait(lambda: len(rex.calls("split")) == 5, "the attempt")
    s.see(b"no such block", "what went wrong")
    (rex.dir / "broken").unlink()
    check(len(s.api.bodies) == 4, "none of this went to the model", str(len(s.api.bodies)))


def check_model_panes(s, what):
    rex, bodies = s.rex, s.api.bodies
    s.say("show me both", 5)
    results = json.dumps(bodies[-1]["messages"][-8:])
    first = json.dumps([bodies[0]["messages"], bodies[0]["system"]])
    check("panes: Shows things in split panes" in first and "never on your own" not in first,
          f"{what}: the model knows of the skill, not its text")
    s.wait(lambda: "ended with exit code 3" in rex.out(5) and "a new file" in rex.out(6), "the model's panes")
    check("process 2 is in a pane below" in results and "the diff is in a pane" in results and "there is no process 9" in results,
          f"{what}: the model can show them too, and is told what happened", results)
    check(not any("--focus=true" in c for c in rex.calls("split")[5:]), f"{what}: which never takes the keyboard")


def check_crash_cleanup(s, what):
    """serane goes away without a word."""
    rex = s.rex
    s.kill()
    until(lambda: not rex.alive(1), "the log's pane to notice")
    check(True, "the panes close if serane crashes")
    until(lambda: not any(map(rex.alive, (5, 6))), "the others to close")
    closed = {c[2] for c in rex.calls("block", "close")}
    check(sorted(p.name for p in s.installed.iterdir()) == shipped(), f"{what}: it leaves nothing in its folder")
    check(closed <= {f"pane-{i}" for i in range(1, 7)}, f"{what}: it closes only its own panes", str(closed))


def session(tmp):
    what = "text"
    s = Session(pathlib.Path(tmp, what))
    make_changes(s.ws)
    api = Api(script())
    env = {"ANTHROPIC_BASE_URL": f"http://127.0.0.1:{api.server.server_port}", "GIT_CONFIG_GLOBAL": "/dev/null"}
    s.start(api, env, args=("--no-wake", "--sudo"))
    for phase in (check_process_pane, check_second_pane, check_diff, check_stop_and_failure, check_model_panes,
                  check_crash_cleanup):
        phase(s, what)


def elsewhere(tmp):
    s = Session(pathlib.Path(tmp))
    s.start(Api([]), {"TMUX": "x"}, plain=True)
    s.t.send("/diff\r")
    s.see(b"need the Rex terminal", "the reason")
    check(not s.rex.calls(), "inside tmux, nothing is opened, and it says why")
    s.kill()


with tempfile.TemporaryDirectory() as tmp:
    session(tmp)
    elsewhere(tmp)
    print("all rex plugin tests passed")
