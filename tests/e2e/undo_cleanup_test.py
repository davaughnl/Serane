"""Saving and restoring files, against a mock API. argv: ax binary, and optionally the tests to run."""
import http.server, json, os, random, shutil, stat, subprocess, sys, tempfile, time
from contextlib import ExitStack

from mock_http import serve

AX = os.path.abspath(sys.argv[1])


def check(ok, what, detail=""):
    if not ok:
        raise SystemExit(f"FAIL: {what}\n{detail}")
    print("ok:", what)


class Api:
    """Answers request i with script[i] (the last one repeats): text or [tool, input] calls."""

    def __init__(self, script):
        self.bodies = []
        api = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a): pass

            def do_POST(self):
                api.bodies.append(json.loads(self.rfile.read(int(self.headers["content-length"]))))
                n = len(api.bodies)
                step = script[min(n, len(script)) - 1]
                if isinstance(step, str):
                    blocks = [({"type": "text", "text": ""}, {"type": "text_delta", "text": step})]
                else:
                    blocks = [({"type": "tool_use", "id": f"t{n}_{i}", "name": name, "input": {}},
                               {"type": "input_json_delta", "partial_json": json.dumps(arg)}) for i, (name, arg) in enumerate(step)]
                events = [("message_start", {"message": {"usage": {"input_tokens": 1}}})]
                for i, (block, delta) in enumerate(blocks):
                    events += [("content_block_start", {"index": i, "content_block": block}),
                               ("content_block_delta", {"index": i, "delta": delta}), ("content_block_stop", {"index": i})]
                events += [("message_delta", {"delta": {"stop_reason": "end_turn" if isinstance(step, str) else "tool_use"},
                                              "usage": {"output_tokens": 1}}), ("message_stop", {})]
                out = "".join(f"event: {e}\ndata: {json.dumps({'type': e, **d})}\n\n" for e, d in events).encode()
                self.send_response(200)
                self.send_header("content-length", str(len(out)))
                self.end_headers()
                self.wfile.write(out)

        self.env = {**local_env(), "ANTHROPIC_API_KEY": "test", "ANTHROPIC_BASE_URL": serve(servers, Handler)}


def local_env():
    return {"PATH": os.environ["PATH"], "HOME": home}


def bash(*commands): return [["bash", {"command": c}] for c in commands]


def turn(calls, *args, prompt="do it", cwd=None, env=None):
    api = Api([calls, "done"])
    p = subprocess.run([AX, "-y", "--no-save", *args, prompt], cwd=cwd or ws, env={**api.env, **(env or {})},
                       stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=60)
    check(p.returncode == 0, f"turn: {prompt}", p.stdout + p.stderr)
    return p.stdout + p.stderr


def ax(*args, cwd=None, code=0, env=None):
    p = subprocess.run([AX, *args], cwd=cwd or ws, env={**local_env(), **(env or {})}, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                       timeout=60)
    out = p.stdout + p.stderr
    if p.returncode != code:
        raise SystemExit(f"FAIL: ax {' '.join(args)} exited {p.returncode}\n{out}")
    return out


def store():
    return next(f"{home}/.pikachu/undo/{s}" for s in os.listdir(f"{home}/.pikachu/undo") if s.startswith("my_project-"))


def saves(path=None):
    """Every save's id, the oldest first."""
    return git("--git-dir", path or store(), "log", "--reverse", "--format=%H", "refs/ax/timeline").split()


def disk(path):
    size = 0
    for d, _, files in os.walk(path):
        for f in files:
            try:
                size += os.lstat(os.path.join(d, f)).st_blocks * 512
            except FileNotFoundError:  # a clean-up is running
                pass
    return size


def sound(path=None):
    """Every object that any save needs is there, and intact."""
    p = subprocess.run(["git", "--git-dir", path or store(), "fsck", "--strict", "--full"], capture_output=True, text=True)
    return p.returncode == 0 and not any(w in p.stdout + p.stderr for w in ("missing", "error", "broken", "Could not")), p.stdout + p.stderr


def put(path, data="", mode=None):
    path = os.path.join(ws, path)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode())
    if mode is not None:
        os.chmod(path, mode)


def get(path):
    with open(os.path.join(ws, path), "rb") as f:
        return f.read()


def has(path): return os.path.lexists(os.path.join(ws, path))


def git(*args, cwd=None):
    return subprocess.run(["git", *args], cwd=cwd or ws, env={"PATH": os.environ["PATH"], "HOME": home, "GIT_CONFIG_NOSYSTEM": "1"},
                          capture_output=True, text=True, check=True).stdout


def repo(cwd=None):
    git("init", "-q", cwd=cwd)
    git("config", "user.name", "t", cwd=cwd)
    git("config", "user.email", "t@example.com", cwd=cwd)


def tree(skip=(".git",)):
    """Everything in the project: type, permissions and content."""
    out = {}
    for d, dirs, files in os.walk(ws):
        dirs[:] = [x for x in dirs if x not in skip]
        for name in files + [x for x in dirs if os.path.islink(os.path.join(d, x))]:
            p = os.path.join(d, name)
            st = os.lstat(p)
            data = os.readlink(p) if stat.S_ISLNK(st.st_mode) else open(p, "rb").read()
            out[os.path.relpath(p, ws)] = (stat.S_IFMT(st.st_mode), 0 if stat.S_ISLNK(st.st_mode) else stat.S_IMODE(st.st_mode), data)
    return out


def test_old_saves_are_dropped():
    contents = {}
    put("same", "never changes")
    for i in range(12):
        turn(bash(f"printf {i} > a; printf {i} > only{i}", f"printf {i}b > b"), prompt=f"turn {i}")
        contents[saves()[-1]] = tree()
    before = saves()
    time.sleep(2)
    check(saves() == before, "nothing is dropped before it is due")
    ax("undo-cleanup", env={"PIKACHU_UNDO_DAYS": "0.00001"})
    left = saves()
    check(len(left) == 11 and left == before[-len(left):], "old saves are dropped, and the rest keep their ids",
          f"{len(before)} -> {len(left)}")
    ok, out = sound()
    check(ok and subprocess.run(["git", "--git-dir", store(), "cat-file", "-e", before[0]], capture_output=True).returncode != 0,
          "what was only in those is deleted, and nothing else", out)
    for i in range(11, 6, -1):
        check(f'"turn {i}"' in ax("undo") and get("b") == f"{i - 1}b".encode() and not has(f"only{i}"), f"turn {i} can be undone whole")
    check("nothing" in ax("undo", code=1) and get("b") == b"6b", "turns that were dropped can't, not even in part")
    ax("redo")
    check(get("b") == b"7b", "and redo still works")
    for id in [i for i in left if i in contents]:
        ax("restore", id, "-y")
        check(tree() == contents[id], f"save {id[:8]} still restores exactly")


def test_size_limit():
    limit = {"PIKACHU_UNDO_GB": "0.05"}  # so 10 MB for each project
    rnd = random.Random(1)
    data = {}
    put("big", b"")
    for i in range(16):
        data[i] = rnd.randbytes(1 << 20)
        with open(f"{work}/next", "wb") as f:
            f.write(data[i])
        turn(bash(f"cp '{work}/next' big"), prompt=f"big {i}")
    before, size = saves(), disk(store())
    ax("undo-cleanup", env=limit)
    left, after = saves(), disk(store())
    check(size > 16e6 and after < 7.6e6 and left == before[-len(left):], "the oldest saves are dropped to fit a size limit",
          f"{size} -> {after}, {len(before)} -> {len(left)}")
    check(sound()[0], "and the rest are sound", sound()[1])
    ids_then, changed = saves(), os.stat(store() + "/cleaned").st_mtime_ns
    # What a git that is stopped at a bad moment leaves, and won't work with.
    for name in ("packed-refs.new", "packed-refs.lock", "gc.pid"):
        open(f"{store()}/{name}", "w").close()
    ax("undo-cleanup", env=limit)
    check(saves() == ids_then and os.stat(store() + "/cleaned").st_mtime_ns > changed, "cleaning up again drops nothing more")
    ax("undo")
    ax("undo")
    check(get("big") == data[13], "recent turns still undo exactly")

    ax("undo-cleanup", env={"PIKACHU_UNDO_GB": "0.000001"})
    check(len(saves()) >= 6 and disk(store()) > 1 << 20, "the latest are kept, whatever the limit", str(len(saves())))
    out = ax("restore", env=limit)
    check(" of 10.2 MB for this project" in out and "of 51.2 MB in all" in out and "30 days" in out, "what they use is shown", out)
    out = ax("restore", env={"PIKACHU_UNDO_GB": "-1", "PIKACHU_UNDO_DAYS": "zero"})
    check("of 1.0 GB for this project" in out and "of 5.0 GB in all" in out and "30 days" in out, "bad limits are ignored", out)


def test_cleans_up_by_itself():
    limit = {"PIKACHU_UNDO_GB": "0.05"}
    rnd = random.Random(2)
    put("big", b"")
    peak = 0
    for i in range(60):  # one after another, so no clean-up has time to finish by itself
        with open(f"{work}/next", "wb") as f:
            f.write(rnd.randbytes(1 << 20))
        turn(bash(f"cp '{work}/next' big"), prompt=f"big {i}", env=limit)
        peak = max(peak, disk(store()))
    end = time.time() + 20
    while disk(store()) > 22e6 and time.time() < end:
        time.sleep(0.1)
    check(os.path.exists(store() + "/cleaned") and peak < 45e6 and disk(store()) < 22e6, "it stays small without being asked",
          f"peak {peak}, {len(saves())} saves")
    ok, out = sound()
    check(ok, "and sound", out)


def test_interrupted_clean_up():
    """Clean-ups that are killed or have to make way, while ax keeps saving."""
    rnd = random.Random(3)
    tight = {**local_env(), "PIKACHU_UNDO_GB": "0.01", "PIKACHU_UNDO_DAYS": "0.00002"}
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
        p = subprocess.Popen([AX, "undo-cleanup"], cwd=ws, env=tight, start_new_session=True, stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL)
        time.sleep(rnd.random() * 0.15)
        if i % 3 == 0:
            os.kill(p.pid, 9)  # git is in its own process group, so it carries on
        start = time.time()
        ax("restore")
        slowest = max(slowest, time.time() - start)
        p.wait()
        id = saves()[-1]
        shutil.rmtree(f"{ws}/many")
        os.remove(f"{ws}/again")
        ax("restore", id, "-y")
        if tree() != expected or not sound()[0]:
            check(False, f"round {i}", sound()[1])
    check(True, "nothing that is kept is ever lost")
    check(slowest < 5, f"and saving doesn't have to wait for it ({slowest:.1f}s at most)")
    for name in ("index.lock", "refs/ax/timeline.lock", "packed-refs.lock", "gc.pid"):
        open(f"{store()}/{name}", "w").close()
    put("again", "x")
    ax("restore")
    subprocess.run([AX, "undo-cleanup"], cwd=ws, env=tight, check=True)
    check(get("again") == b"x" and sound()[0], "what a killed git leaves behind doesn't stop it")


def test_other_projects():
    base = f"{home}/.pikachu/undo"

    def project(name, days, size=1000):
        path = os.path.join(work, name)
        os.makedirs(path)
        with open(f"{path}/file", "wb") as f:
            f.write(random.randbytes(size))
        ax("restore", cwd=path)
        found = next(f"{base}/{s}" for s in os.listdir(base) if s.startswith(name + "-"))
        for f in ("used", "index", "root"):
            os.utime(f"{found}/{f}", (time.time() - days * 86400,) * 2)
        return found

    outside = os.path.join(work, "outside")
    os.makedirs(f"{outside}/objects")
    open(f"{outside}/root", "w").close()
    os.utime(f"{outside}/root", (0, 0))
    unused, recent = project("unused", 31), project("recent", 29)
    os.symlink(outside, f"{base}/link")
    os.makedirs(f"{base}/not-ours")
    os.utime(f"{base}/not-ours", (0, 0))
    shutil.copytree(recent, f"{recent}.deleting-0123")
    put("a", "1")
    ax("restore")
    ax("undo-cleanup")
    check(not os.path.exists(unused) and os.path.exists(recent), "saves that haven't been used for 30 days are deleted")
    check(os.path.exists(f"{outside}/root") and os.path.islink(f"{base}/link") and os.path.isdir(f"{base}/not-ours"),
          "nothing else in the folder is, or anything it links to")
    check(not os.path.exists(f"{recent}.deleting-0123"), "a deletion that was cut short is finished")

    middle, today = project("middle", 5, 3 << 20), project("today", 0.5, 3 << 20)
    ax("undo-cleanup", env={"PIKACHU_UNDO_GB": "0.004"})
    check(not os.path.exists(recent) and not os.path.exists(middle) and os.path.exists(today) and os.path.exists(store()),
          "over the total limit, the least recently used go first, but none from the last day")
    ax("restore", cwd=os.path.join(work, "middle"))
    check(any(s.startswith("middle-") for s in os.listdir(base)), "a project whose saves were deleted starts again")


AGENT = r"""
import json, os, sys
def send(m): print(json.dumps({"jsonrpc": "2.0", **m}), flush=True)
for line in sys.stdin:
    m = json.loads(line)
    if m.get("method") == "initialize": send({"id": m["id"], "result": {"protocolVersion": 1}})
    elif m.get("method") == "session/new": send({"id": m["id"], "result": {"sessionId": "s"}})
    elif m.get("method") == "session/prompt":
        with open(sys.argv[1], "a") as f: f.write(json.dumps([b["text"] for b in m["params"]["prompt"]]) + "\n")
        if m["params"]["prompt"][-1]["text"] == "delete": os.remove("a")
        send({"id": m["id"], "result": {"stopReason": "end_turn"}})
"""


def test_other_agents():
    put("a", "1")
    log = os.path.join(work, "log")
    os.makedirs(f"{home}/.pikachu", exist_ok=True)
    with open(f"{home}/.pikachu/agents.json", "w") as f:
        json.dump({"agents": {"mock": {"label": "Mock", "command": sys.executable, "args": ["-c", AGENT, log]}}}, f)
    p = subprocess.run([AX, "-a", "mock"], input="delete\n/undo\nnext\nlast\n/exit\n", cwd=ws, env=local_env(),
                       capture_output=True, text=True, timeout=30)
    sent = [json.loads(l) for l in open(log)]
    check(get("a") == b"1" and "1 file changed · /undo" in p.stdout and 'undid "delete"' in p.stdout,
          "what other agents change can be undone", p.stdout + p.stderr)
    check(len(sent[1]) == 2 and "The user undid file changes" in sent[1][0] and sent[1][1] == "next" and sent[2] == ["last"],
          "and they are told once", str(sent))


with tempfile.TemporaryDirectory() as base:
    base = os.path.realpath(base)
    tests = [
        test_old_saves_are_dropped,
        test_size_limit,
        test_cleans_up_by_itself,
        test_interrupted_clean_up,
        test_other_projects,
        test_other_agents,
    ]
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
