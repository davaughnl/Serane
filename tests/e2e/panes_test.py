"""Panes in Rex: /ps open, /ps close and /diff, with a stand-in for the rex command that runs what it is asked to.
argv: pikachu binary, and --pixel if it has the pixel interface."""
import json, os, pathlib, signal, subprocess, sys, tempfile, time

from pixel_test import Api, Terminal, check, until

FAKE = r'''#!/usr/bin/python3
import json, os, signal, subprocess, sys
d = os.path.dirname(os.path.abspath(__file__))
args = [a for a in sys.argv[1:] if not a.startswith(("--timeout", "--color"))]
with open(d + "/calls", "a") as f: f.write(json.dumps(args) + "\n")
def pid(i):
    try: return int(open(f"{d}/{i}.pid").read())
    except OSError: return 0
def alive(i):
    if not pid(i): return False
    return bool(subprocess.run(["/bin/ps", "-o", "stat=", "-p", str(pid(i))], capture_output=True, text=True).stdout.strip(" \nZ+"))
if args[0] == "split":
    if os.path.exists(d + "/broken"): sys.exit("no such block")
    i = "pane-%d" % (1 + len([f for f in os.listdir(d) if f.endswith(".pid")]))
    argv = args[args.index("--") + 1:]
    if argv[0] == "less": argv = ["/bin/sh", "-c", 'cat "$1"; exec sleep 60', "sh", argv[-1]]
    p = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=open(f"{d}/{i}.out", "wb"), start_new_session=True)
    open(f"{d}/{i}.pid", "w").write(str(p.pid))
    print(json.dumps({"anchor_id": "own", "block_ids": [i], "split_ids": ["split-1"]}))
elif args[:2] == ["block", "inspect"]: sys.exit(0 if alive(args[2]) else 1)
elif args[:2] == ["block", "close"] and alive(args[2]): os.kill(pid(args[2]), signal.SIGTERM)
'''


class Rex:
    def __init__(self, folder):
        self.dir = pathlib.Path(folder)
        self.dir.mkdir()
        (self.dir / "rex").write_text(FAKE)
        (self.dir / "rex").chmod(0o755)

    def calls(self, *start):
        try: lines = (self.dir / "calls").read_text().splitlines()
        except OSError: return []
        return [c for c in map(json.loads, lines) if c[:len(start)] == list(start)]

    def out(self, n):
        try: return (self.dir / f"pane-{n}.out").read_text()
        except OSError: return ""

    def alive(self, n):
        pid = (self.dir / f"pane-{n}.pid").read_text()
        return bool(subprocess.run(["/bin/ps", "-o", "stat=", "-p", pid], capture_output=True, text=True).stdout.strip(" \nZ+"))


def session(tmp, plain):
    what = "text" if plain else "pixel"
    root = pathlib.Path(tmp, what)
    ws, home = root / "ws", root / "home"
    ws.mkdir(parents=True), home.mkdir()
    rex = Rex(root / "rex-bin")
    git = lambda *a: subprocess.run(["git", "-C", str(ws), "-c", "user.name=t", "-c", "user.email=t@t", *a], check=True, capture_output=True)
    git("init", "-q")
    (ws / "a.txt").write_text("old line\n")
    git("add", "."), git("commit", "-qm", "x")
    (ws / "a.txt").write_text("new \x1b]0;title\x07line\n")
    (ws / "fresh.txt").write_text("a new file\n")

    server = "for i in $(seq 1 400); do echo tick $i; sleep 0.1; done"
    start = lambda command: [["bash", {"command": command, "wait_ms": 200}]]
    api = Api([start(server), "One.", start("echo second; sleep 1; printf unfinished; exit 3"), "Two."])
    env = {"ANTHROPIC_API_KEY": "test", "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{api.server.server_port}",
           "REX_BLOCK": "own", "REX_BIN_DIR": str(rex.dir), "PIKACHU_APPROVALS": "yolo"}
    t = Terminal(api, str(ws), str(home), plain=plain, env=env, args=("--no-wake", "--yolo"))
    until(lambda: b"\xe2\x80\xba" in t.raw if plain else t.alt and t.images > 0, "the interface", pump=t.pump)

    def say(text, replies=0):
        n = len(api.bodies)
        t.send(text + "\r")
        until(lambda: len(api.bodies) >= n + replies, text, pump=t.pump)
        t.pump(0.6)

    say("/ps open")
    check(not rex.calls("split"), f"{what}: nothing to show yet")
    say("start it", 2)
    check(not rex.calls(), f"{what}: no pane opens by itself", str(rex.calls()))
    say("/ps open 1")
    until(lambda: "tick 5\n" in rex.out(1), "the log", pump=t.pump)
    split = rex.calls("split")[0]
    check({"--block=own", "--split=below", "--focus=false", "--shell=none"} <= set(split) and "tick 1\n" in rex.out(1),
          f"{what}: a process's whole output, below and without the keyboard", str(split) + rex.out(1))
    seen = rex.out(1)
    until(lambda: len(rex.out(1)) > len(seen) + 20, "more of it", pump=t.pump)
    check(True, f"{what}: it goes on as the process does")
    say("/ps open 1")
    check(len(rex.calls("split")) == 1 and rex.calls("block", "focus", "pane-1"), f"{what}: one that is open is shown, not opened again")

    say("start another", 2)
    say("/ps open")
    until(lambda: "ended with exit code 3" in rex.out(2), "the end", pump=t.pump)
    check("--block=pane-1" in rex.calls("split")[1] and "--split=right" in rex.calls("split")[1],
          f"{what}: the newest one, beside the first", str(rex.calls("split")))
    check(rex.out(2).index("second\n") < rex.out(2).index("unfinished\n") < rex.out(2).index("[ended") and rex.alive(2),
          f"{what}: how it ended is shown after all it wrote, and stays", rex.out(2))
    say("/ps close 2")
    until(lambda: not rex.alive(2), "the pane to close", pump=t.pump)
    check(rex.alive(1), f"{what}: only that one closes")

    say("/diff")
    until(lambda: "a new file" in rex.out(3), "the diff", pump=t.pump)
    d = rex.out(3)
    check("--focus=true" in rex.calls("split")[2] and "--block=own" in rex.calls("split")[2] and "-old line" in d and "+new" in d,
          f"{what}: /diff shows the changes and new files", d)
    check("\x1b]" not in d and "\x07" not in d, f"{what}: control characters in files aren't sent to the terminal", repr(d))
    say("/diff")
    until(lambda: "a new file" in rex.out(4) and not rex.alive(3), "the next diff to replace it", pump=t.pump)
    check(True, f"{what}: the next one replaces it")

    say("/stop 1")
    until(lambda: "[stopped]" in rex.out(1), "the stop", pump=t.pump)
    check(rex.alive(1), f"{what}: /stop is shown in the pane")
    (rex.dir / "broken").touch()
    say("/ps open 2")
    if plain: check(b"no such block" in t.raw, "what went wrong is said")
    (rex.dir / "broken").unlink()

    if plain:  # it goes away without a word
        os.kill(t.pid, signal.SIGKILL), os.waitpid(t.pid, 0)
        until(lambda: not rex.alive(1), "the log's pane to notice")
        check(True, "a process's pane closes if pikachu crashes")
        os.kill(int((rex.dir / "pane-4.pid").read_text()), signal.SIGTERM)
    else:
        t.send("/exit\r")
        until(t.exited, "pikachu to exit", pump=t.pump)
        until(lambda: not rex.alive(1) and not rex.alive(4), "its panes to close")
        check(True, f"{what}: its panes close with it")
    closed = {c[2] for c in rex.calls("block", "close")}
    check(closed <= {"pane-1", "pane-2", "pane-3", "pane-4"}, f"{what}: it closes only its own panes", str(closed))


def elsewhere(tmp):
    ws, home = pathlib.Path(tmp, "ws"), pathlib.Path(tmp, "home")
    ws.mkdir(), home.mkdir()
    rex = Rex(pathlib.Path(tmp, "rex-bin"))
    t = Terminal(Api([]), str(ws), str(home), plain=True, env={"ANTHROPIC_API_KEY": "test", "REX_BLOCK": "own", "TMUX": "x", "REX_BIN_DIR": str(rex.dir)})
    until(lambda: b"\xe2\x80\xba" in t.raw, "the interface", pump=t.pump)
    t.send("/diff\r")
    until(lambda: b"needs Rex" in t.raw, "the reason", pump=t.pump)
    check(not rex.calls(), "inside tmux, nothing is opened, and it says why")
    os.kill(t.pid, signal.SIGKILL), os.waitpid(t.pid, 0)


with tempfile.TemporaryDirectory() as tmp:
    session(tmp, plain=True)
    if "--pixel" in sys.argv: session(tmp, plain=False)
    elsewhere(tmp)
    print("all pane tests passed")
