"""Saving and restoring files, against a mock API. argv: ax binary, and optionally the tests to run."""
import http.server, json, os, random, shutil, stat, subprocess, sys, tempfile, time
from contextlib import ExitStack

from mock_http import serve
from terminal_test import check, reply

AX = os.path.abspath(sys.argv[1])
MB = 1 << 20


class Handler(http.server.BaseHTTPRequestHandler):
    """Answers request i with script[i] (the last one repeats): text or [tool, input] calls."""
    script, asked = (), 0

    def log_message(self, *a): pass

    def do_POST(self):
        self.rfile.read(int(self.headers["content-length"]))
        cls = type(self)
        cls.asked += 1
        out = reply(cls.script[min(cls.asked, len(cls.script)) - 1], cls.asked)
        self.send_response(200)
        self.send_header("content-length", str(len(out)))
        self.end_headers()
        self.wfile.write(out)


def local_env():
    return {"PATH": os.environ["PATH"], "HOME": home}


def bash(*commands): return [["bash", {"command": c}] for c in commands]


def program(*args, env=None, cwd=None, seconds=60, **how):
    """Runs serane in the project, with a plain environment and whatever `env` adds."""
    if "input" not in how:
        how["stdin"] = subprocess.DEVNULL
    return subprocess.run([AX, *args], cwd=cwd or ws, env={**local_env(), **(env or {})}, capture_output=True, text=True,
                          timeout=seconds, **how)


def turn(calls, *args, prompt="do it", env=None):
    """One prompt, for which the model makes `calls`."""
    url = serve(servers, type("Script", (Handler,), {"script": [calls, "done"]}))
    mock = {"ANTHROPIC_API_KEY": "test", "ANTHROPIC_BASE_URL": url}
    p = program("-y", "--no-save", *args, prompt, env={**mock, **(env or {})})
    check(p.returncode == 0, f"turn: {prompt}", p.stdout + p.stderr)
    return p.stdout + p.stderr


def ax(*args, cwd=None, code=0, env=None):
    p = program(*args, cwd=cwd, env=env)
    out = p.stdout + p.stderr
    if p.returncode != code:
        raise SystemExit(f"FAIL: ax {' '.join(args)} exited {p.returncode}\n{out}")
    return out


# ---- the store of saves

def undo_dir():
    return f"{home}/.serane/undo"


def stored(prefix):
    """The folder that holds the saves of the project whose name starts with `prefix`."""
    return next(f"{undo_dir()}/{name}" for name in os.listdir(undo_dir()) if name.startswith(prefix))


def store():
    return stored("my_project-")


def store_git(*args, **how):
    return subprocess.run(["git", "--git-dir", store(), *args], capture_output=True, text=True, **how)


def saves():
    """Every save's id, the oldest first."""
    return store_git("log", "--reverse", "--format=%H", "refs/ax/timeline", check=True).stdout.split()


def disk():
    size = 0
    for folder, _, files in os.walk(store()):
        for name in files:
            try:
                size += os.lstat(os.path.join(folder, name)).st_blocks * 512
            except FileNotFoundError:  # a clean-up is running
                pass
    return size


def sound():
    """Whether every object that any save needs is there and intact, and what git said."""
    p = store_git("fsck", "--strict", "--full")
    said = p.stdout + p.stderr
    return p.returncode == 0 and not any(word in said for word in ("missing", "error", "broken", "Could not")), said


def leave_behind(names):
    """Files that a git stopped at a bad moment leaves, and won't work with."""
    for name in names:
        open(f"{store()}/{name}", "w").close()


# ---- the project

def put(path, data=""):
    path = os.path.join(ws, path)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode())


def get(path):
    with open(os.path.join(ws, path), "rb") as f:
        return f.read()


def has(path): return os.path.lexists(os.path.join(ws, path))


def entry(path):
    """Type, permissions and content, without following a link."""
    st = os.lstat(path)
    if stat.S_ISLNK(st.st_mode):
        return stat.S_IFLNK, 0, os.readlink(path)
    with open(path, "rb") as f:
        return stat.S_IFMT(st.st_mode), stat.S_IMODE(st.st_mode), f.read()


def tree(skip=(".git",)):
    """Everything in the project."""
    out = {}
    for folder, dirs, files in os.walk(ws):
        dirs[:] = [d for d in dirs if d not in skip]
        links = [d for d in dirs if os.path.islink(os.path.join(folder, d))]
        for name in files + links:
            path = os.path.join(folder, name)
            out[os.path.relpath(path, ws)] = entry(path)
    return out


def large_turn(source, data, name, env=None):
    """A turn that puts `data` in the file `big`."""
    with open(source, "wb") as f:
        f.write(data)
    turn(bash(f"cp '{source}' big"), prompt=name, env=env)


# ---- tests

def test_old_saves_are_dropped():
    contents = {}
    put("same", "never changes")
    for i in range(12):
        turn(bash(f"printf {i} > a; printf {i} > only{i}", f"printf {i}b > b"), prompt=f"turn {i}")
        contents[saves()[-1]] = tree()
    before = saves()
    time.sleep(2)
    check(saves() == before, "nothing is dropped before it is due")
    ax("undo-cleanup", env={"SERANE_UNDO_DAYS": "0.00001"})
    left = saves()
    check(len(left) == 11 and left == before[-len(left):], "old saves are dropped, and the rest keep their ids",
          f"{len(before)} -> {len(left)}")
    ok, out = sound()
    gone = store_git("cat-file", "-e", before[0]).returncode != 0
    check(ok and gone, "what was only in those is deleted, and nothing else", out)
    for i in reversed(range(7, 12)):
        undone = f'"turn {i}"' in ax("undo")
        check(undone and get("b") == f"{i - 1}b".encode() and not has(f"only{i}"), f"turn {i} can be undone whole")
    check("nothing" in ax("undo", code=1) and get("b") == b"6b", "turns that were dropped can't, not even in part")
    ax("redo")
    check(get("b") == b"7b", "and redo still works")
    for save, expected in contents.items():
        if save in left:
            ax("restore", save, "-y")
            check(tree() == expected, f"save {save[:8]} still restores exactly")


def test_size_limit():
    limit = {"SERANE_UNDO_GB": "0.05"}  # so 10 MB for each project
    rnd = random.Random(1)
    data = [rnd.randbytes(MB) for _ in range(16)]
    put("big", b"")
    for i, content in enumerate(data):
        large_turn(f"{work}/next", content, f"big {i}")
    before, size = saves(), disk()
    ax("undo-cleanup", env=limit)
    left, after = saves(), disk()
    check(size > 16e6 and after < 7.6e6 and left == before[-len(left):], "the oldest saves are dropped to fit a size limit",
          f"{size} -> {after}, {len(before)} -> {len(left)}")
    ok, out = sound()
    check(ok, "and the rest are sound", out)
    cleaned = f"{store()}/cleaned"
    then = os.stat(cleaned).st_mtime_ns
    leave_behind(("packed-refs.new", "packed-refs.lock", "gc.pid"))
    ax("undo-cleanup", env=limit)
    check(saves() == left and os.stat(cleaned).st_mtime_ns > then, "cleaning up again drops nothing more")
    ax("undo")
    ax("undo")
    check(get("big") == data[13], "recent turns still undo exactly")

    ax("undo-cleanup", env={"SERANE_UNDO_GB": "0.000001"})
    check(len(saves()) >= 6 and disk() > MB, "the latest are kept, whatever the limit", str(len(saves())))
    shown = (({**limit}, ("10.2 MB", "51.2 MB"), "what they use is shown"),
             ({"SERANE_UNDO_GB": "-1", "SERANE_UNDO_DAYS": "zero"}, ("1.0 GB", "5.0 GB"), "bad limits are ignored"))
    for env, (project, total), what in shown:
        out = ax("restore", env=env)
        parts = (f" of {project} for this project", f"of {total} in all", "30 days")
        check(all(part in out for part in parts), what, out)


def test_cleans_up_by_itself():
    limit = {"SERANE_UNDO_GB": "0.05"}
    rnd = random.Random(2)
    put("big", b"")
    peak = 0
    for i in range(60):  # one after another, so no clean-up has time to finish by itself
        large_turn(f"{work}/next", rnd.randbytes(MB), f"big {i}", env=limit)
        peak = max(peak, disk())
    end = time.time() + 20
    while disk() > 22e6 and time.time() < end:
        time.sleep(0.1)
    check(os.path.exists(store() + "/cleaned") and peak < 45e6 and disk() < 22e6, "it stays small without being asked",
          f"peak {peak}, {len(saves())} saves")
    ok, out = sound()
    check(ok, "and sound", out)


def save_during_clean_up(env, kill):
    """Saves while a clean-up, which may be killed, is at work. Returns how long saving took."""
    p = subprocess.Popen([AX, "undo-cleanup"], cwd=ws, env=env, start_new_session=True, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL)
    time.sleep(kill[0])
    if kill[1]:
        os.kill(p.pid, 9)  # git is in its own process group, so it carries on
    start = time.time()
    ax("restore")
    took = time.time() - start
    p.wait()
    return took


def test_interrupted_clean_up():
    """Clean-ups that are killed or have to make way, while ax keeps saving."""
    rnd = random.Random(3)
    tight = {**local_env(), "SERANE_UNDO_GB": "0.01", "SERANE_UNDO_DAYS": "0.00002"}
    for i in range(1500):
        put(f"many/{i % 40}/{i}", rnd.randbytes(300))
    ax("restore")
    old = rnd.randbytes(200000)
    slowest = 0
    for i in range(14):
        # The same content comes and goes, so it can be in a save that is being dropped as it is saved again.
        put("again", old if i % 2 else rnd.randbytes(200000))
        for k in range(20):
            put(f"many/{k}/{k}", rnd.randbytes(300))
        expected = tree()
        slowest = max(slowest, save_during_clean_up(tight, (rnd.random() * 0.15, i % 3 == 0)))
        latest = saves()[-1]
        shutil.rmtree(f"{ws}/many")
        os.remove(f"{ws}/again")
        ax("restore", latest, "-y")
        if tree() != expected or not sound()[0]:
            check(False, f"round {i}", sound()[1])
    check(True, "nothing that is kept is ever lost")
    check(slowest < 5, f"and saving doesn't have to wait for it ({slowest:.1f}s at most)")
    leave_behind(("index.lock", "refs/ax/timeline.lock", "packed-refs.lock", "gc.pid"))
    put("again", "x")
    ax("restore")
    subprocess.run([AX, "undo-cleanup"], cwd=ws, env=tight, check=True)
    check(get("again") == b"x" and sound()[0], "what a killed git leaves behind doesn't stop it")


def age(path, days):
    os.utime(path, (time.time() - days * 86400,) * 2)


def another_project(name, days, size=1000):
    """A second project, with saves last used `days` ago. Returns where they are."""
    path = os.path.join(work, name)
    os.makedirs(path)
    with open(f"{path}/file", "wb") as f:
        f.write(random.randbytes(size))
    ax("restore", cwd=path)
    found = stored(name + "-")
    for marker in ("used", "index", "root"):
        age(f"{found}/{marker}", days)
    return found


def test_other_projects():
    outside = os.path.join(work, "outside")
    os.makedirs(f"{outside}/objects")
    open(f"{outside}/root", "w").close()
    os.utime(f"{outside}/root", (0, 0))
    unused, recent = another_project("unused", 31), another_project("recent", 29)
    link, foreign, halfway = f"{undo_dir()}/link", f"{undo_dir()}/not-ours", f"{recent}.deleting-0123"
    os.symlink(outside, link)
    os.makedirs(foreign)
    os.utime(foreign, (0, 0))
    shutil.copytree(recent, halfway)
    put("a", "1")
    ax("restore")
    ax("undo-cleanup")
    check(not os.path.exists(unused) and os.path.exists(recent), "saves that haven't been used for 30 days are deleted")
    check(os.path.exists(f"{outside}/root") and os.path.islink(link) and os.path.isdir(foreign),
          "nothing else in the folder is, or anything it links to")
    check(not os.path.exists(halfway), "a deletion that was cut short is finished")

    middle, today = another_project("middle", 5, 3 * MB), another_project("today", 0.5, 3 * MB)
    ax("undo-cleanup", env={"SERANE_UNDO_GB": "0.004"})
    gone = not os.path.exists(recent) and not os.path.exists(middle)
    check(gone and os.path.exists(today) and os.path.exists(store()),
          "over the total limit, the least recently used go first, but none from the last day")
    ax("restore", cwd=os.path.join(work, "middle"))
    check(any(name.startswith("middle-") for name in os.listdir(undo_dir())), "a project whose saves were deleted starts again")


AGENT = r"""
import json, os, sys

def prompted(params):
    texts = [block["text"] for block in params["prompt"]]
    with open(sys.argv[1], "a") as log:
        log.write(json.dumps(texts) + "\n")
    if texts[-1] == "delete":
        os.remove("a")
    return {"stopReason": "end_turn"}

METHODS = {"initialize": lambda params: {"protocolVersion": 1}, "session/new": lambda params: {"sessionId": "s"},
           "session/prompt": prompted}

for line in sys.stdin:
    m = json.loads(line)
    if m.get("method") in METHODS:
        print(json.dumps({"jsonrpc": "2.0", "id": m["id"], "result": METHODS[m["method"]](m.get("params"))}), flush=True)
"""


def test_other_agents():
    put("a", "1")
    log = os.path.join(work, "log")
    os.makedirs(f"{home}/.serane", exist_ok=True)
    mock = {"label": "Mock", "command": sys.executable, "args": ["-c", AGENT, log]}
    with open(f"{home}/.serane/agents.json", "w") as f:
        json.dump({"agents": {"mock": mock}}, f)
    p = program("-a", "mock", input="delete\n/undo\nnext\nlast\n/exit\n", seconds=30)
    with open(log) as f:
        sent = [json.loads(line) for line in f]
    check(get("a") == b"1" and "1 file changed · /undo" in p.stdout and 'undid "delete"' in p.stdout,
          "what other agents change can be undone", p.stdout + p.stderr)
    check(len(sent[1]) == 2 and "The user undid file changes" in sent[1][0] and sent[1][1] == "next" and sent[2] == ["last"],
          "and they are told once", str(sent))


with tempfile.TemporaryDirectory() as base:
    base = os.path.realpath(base)
    tests = [test_old_saves_are_dropped, test_size_limit, test_cleans_up_by_itself, test_interrupted_clean_up,
             test_other_projects, test_other_agents]
    for test in tests:
        if len(sys.argv) > 2 and test.__name__ not in sys.argv[2:]:
            continue
        work = os.path.join(base, test.__name__)
        home, ws = os.path.join(work, "home"), os.path.join(work, "my project")
        os.makedirs(home)
        os.makedirs(ws)
        with ExitStack() as servers:
            test()
print("all undo tests passed")
