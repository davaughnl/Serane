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


def ids():
    """The saves that `ax restore` lists, the newest first, as (id, rest of the line)."""
    lines = [l.split("  ", 1) for l in ax("restore").splitlines()]
    return [(l[0], l[1]) for l in lines if len(l) == 2 and len(l[0]) == 8]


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


def test_all_kinds_of_changes():
    repo()
    ran = os.path.join(work, "filter-ran")
    with open(os.path.join(home, ".gitconfig"), "w") as f:
        f.write(f'[filter "evil"]\n\tclean = touch {ran}; tr a-z A-Z\n\tsmudge = touch {ran}; cat\n\trequired = true\n'
                "[core]\n\tautocrlf = true\n")
    put(".gitattributes", "* text=auto\n*.x filter=evil\n*.u working-tree-encoding=UTF-16\n$Id$ ident\n")
    put(".gitignore", ".env\nignored/\n")
    put("crlf.txt", "one\r\ntwo\r\n")
    put("f.x", "lower\n")
    put("bad.u", "not utf-16")
    put("binary", bytes(range(256)) * 50)
    put("empty")
    put("run.sh", "#!/bin/sh\n", 0o755)
    put("private", "p", 0o640)
    put("readonly", "r", 0o444)
    put(".env", "KEY=secret\n", 0o600)
    put("dir/a", "a")
    put("dir/deep/b", "b")
    put("becomes-dir", "file")
    put('odd "name"\n\twith ünï', "odd")
    put("-dash", "dash")
    put("ignored/big", "x")
    os.symlink("dir/a", f"{ws}/link")
    os.symlink("/nonexistent", f"{ws}/dangling")
    os.makedirs(f"{ws}/nested/sub")
    repo(f"{ws}/nested")
    put("nested/inner", "inner")
    put("nested/.gitignore", "secret")
    put("nested/secret", "s")
    before = tree()
    out = turn(bash("printf 'X\\r\\n' > crlf.txt; echo UP > f.x; echo z > bad.u; rm binary empty .env; chmod 644 run.sh private",
                    "rm -f readonly && echo w > readonly; rm -rf dir; echo f > dir; rm becomes-dir; mkdir becomes-dir; echo n > becomes-dir/n",
                    "rm link dangling ./-dash odd*; echo l > link; ln -s x new-link; echo new > new; mkdir -p x/y; echo z > x/y/z",
                    "rm nested/secret; echo changed > nested/inner; echo more > nested/sub/more"), prompt="break everything")
    after = tree()
    check("files changed · pikachu undo" in out and after != before, "changes are counted", out)
    out = ax("undo")
    check(tree() == before, "undo puts back every kind of change exactly, with its permissions",
          out + str({k: (before.get(k), tree().get(k)) for k in {*before, *tree()} if before.get(k) != tree().get(k)})[:3000])
    check('undid "break everything"' in out and not has("x") and "left as they are" not in out, "and says what it did", out)
    check(not os.path.exists(ran), "filters never run")
    ax("redo")
    check(tree() == after, "redo takes it back exactly",
          str({k: (after.get(k), tree().get(k)) for k in {*after, *tree()} if after.get(k) != tree().get(k)})[:3000])
    ax("undo")
    check(tree() == before, "and it can be undone again")


def test_git_is_untouched():
    repo()
    put("a", "1\n")
    put("staged", "1\n")
    git("add", ".")
    git("commit", "-qm", "one")
    put("staged", "2\n")
    git("add", "staged")
    put("a", "2\n")
    put(".git/hooks/post-index-change", f"#!/bin/sh\ntouch {work}/hook-ran\n", 0o755)
    put(".git/hooks/reference-transaction", f"#!/bin/sh\ntouch {work}/hook-ran\n", 0o755)

    def state():
        out = {}
        for d, _, files in os.walk(f"{ws}/.git"):
            for f in files:
                p = os.path.join(d, f)
                out[p] = (open(p, "rb").read(), os.stat(p).st_mtime_ns)
        return out

    before = state()
    turn([["write_file", {"path": "new", "content": "x"}]])
    ax("undo")
    ax("redo")
    ax("restore", ids()[-1][0], "-y")
    check(state() == before and not os.path.exists(f"{work}/hook-ran"),
          "the project's .git is never written, not even its index, and its hooks don't run",
          str([k for k in {*before, *state()} if before.get(k) != state().get(k)]))

    stores = [f"{home}/.pikachu/undo/{s}" for s in os.listdir(f"{home}/.pikachu/undo")]
    check(all(stat.S_IMODE(os.stat(s).st_mode) == 0o700 for s in [f"{home}/.pikachu/undo", *stores]), "only the user can read what is saved")
    for s in stores:
        fsck = subprocess.run(["git", "--git-dir", s, "fsck", "--strict"], capture_output=True, text=True)
        check(fsck.returncode == 0 and "missing" not in fsck.stdout + fsck.stderr, "it is a sound git repository", fsck.stderr)
    api = Api([[["read_file", {"path": stores[0] + "/root"}]], "done"])
    p = subprocess.run([AX, "--no-save", "hi"], cwd=ws, env=api.env, stdin=subprocess.DEVNULL, capture_output=True, text=True)
    check("denied" in p.stdout, "the model must ask to read it", p.stdout)


def test_git_mistakes():
    repo()
    put("a", "1\n")
    git("add", ".")
    git("commit", "-qm", "one")
    git("branch", "other")
    put("a", "2\n")
    git("commit", "-qam", "two")
    head = git("rev-parse", "HEAD").strip()
    put("a", "uncommitted work\n")
    put("untracked", "u")
    turn(bash("git reset -q --hard HEAD~1; git clean -qfd; git branch -D other"))
    check(get("a") == b"1\n" and not has("untracked"), "git discarded uncommitted work")
    out = ax("undo")
    check(get("a") == b"uncommitted work\n" and get("untracked") == b"u", "undo brings it back", out)
    check(head[:12] in out and "branch other was at" in out and "is gone" in out, "and says which branches moved or are gone", out)
    check(git("rev-parse", "HEAD").strip() != head and "other" not in git("branch"), "without changing them")


def test_everything_deleted():
    repo()
    put("src/a", "a")
    put(".env", "e", 0o600)
    before = tree()
    turn(bash("rm -rf ./* ./.[!.]*"))
    check(os.listdir(ws) == [], "the whole project was deleted")
    ax("undo")
    check(tree() == before, "its files come back, even without its .git")


def test_own_edits_are_kept():
    put("a", "1")
    put("b", "1")
    put("c", "1")
    turn(bash("echo 2 > a; echo 2 > b; rm c; echo new > d"), prompt="first")
    put("a", "mine")
    put("d", "mine too")
    out = ax("undo")
    check(get("a") == b"mine" and get("d") == b"mine too" and get("b") == b"1" and get("c") == b"1" and
          "2 files left as they are" in out and "a: it has also been changed" in out, "files changed since are kept", out)
    points = ids()
    first = points[-1][0]
    out = ax("restore", first, code=1)
    check("this changes 2 files" in out and "needs a terminal" in out and get("a") == b"mine", "restore asks first", out)
    ax("restore", first, "-y")
    check(get("a") == b"1" and not has("d"), "restore goes back to a whole earlier state")
    out = ax("undo")
    check(get("a") == b"mine" and get("d") == b"mine too" and "restore" in out, "and undo takes a restore back", out)

    # A change the user made by mistake.
    put("precious", "before")
    ax("restore")
    os.remove(f"{ws}/precious")
    points = ids()
    check("changes pikachu didn't make" in points[0][1], "changes pikachu didn't make are saved too", str(points))
    ax("restore", points[1][0], "-y")
    check(get("precious") == b"before", "so the user's own mistakes can be undone")
    check("there is no save" in ax("restore", "ffffffff", "-y", code=1), "an unknown save is an error")


def test_several_turns():
    put("a", "0")
    for i in "123":
        turn(bash(f"printf {i} > a"), prompt=f"turn {i}")
    ax("undo")
    out = ax("undo")
    check(get("a") == b"1" and '"turn 2"' in out, "undo goes back one turn at a time", out)
    ax("redo")
    check(get("a") == b"2", "redo takes back one undo")
    ax("redo")
    check(get("a") == b"3" and "nothing to redo" in ax("redo", code=1), "until there are none")
    ax("undo")
    turn(bash("printf x > b"), prompt="other")
    check("nothing to redo" in ax("redo", code=1), "a new turn ends redo")
    ax("undo")
    ax("undo")
    ax("undo")
    check(get("a") == b"0" and "nothing to undo" in ax("undo", code=1), "back to the start")

    turn(bash("printf 5 > a"), prompt="five")
    turn(bash("printf x > c"), prompt="six")
    os.remove(f"{ws}/c")
    out = ax("undo")
    check('"five"' in out and get("a") == b"0", "turns with nothing left to undo are skipped", out)


def test_steps_mixed_with_other_changes():
    """Something else changes a file between two of the turn's changes to it."""
    put("a", "0")
    put("b", "0")
    script = [bash("printf 1 > a; printf 1 > b"), bash("printf 2 > a"), "done"]
    api = Api(script)
    original = script[1]

    class Second(list):
        def __iter__(self):  # as the second reply is being made, which takes a real model at least this long
            time.sleep(0.5)  # the save after the first change goes on meanwhile
            put("a", "someone else")
            return super().__iter__()

    script[1] = Second(original)
    subprocess.run([AX, "-y", "--no-save", "mix"], cwd=ws, env=api.env, stdin=subprocess.DEVNULL, capture_output=True, timeout=30)
    out = ax("undo")
    check(get("a") == b"2" and get("b") == b"0" and "a: it has also been changed" in out, "that file is kept", out)


def test_unsaved_files_are_never_lost():
    repo()
    put(".gitignore", "data/\nbuild/\n")
    put("data/precious", "never saved")
    put("a", "1")
    turn(bash("printf '' > .gitignore; echo 2 > a"), prompt="unignore")
    out = ax("undo")
    check(get("data/precious") == b"never saved" and get("a") == b"1" and "may have existed before" in out,
          "files that only stopped being ignored aren't deleted", out)
    ax("restore", ids()[-1][0], "-y")
    check(get("data/precious") == b"never saved", "by restore either")

    # A file becomes a folder, which then gets something that isn't saved.
    put("thing", "file")
    turn(bash("rm thing; mkdir thing; echo n > thing/n"), prompt="swap")
    put("thing/build/out", "not saved")
    out = ax("undo")
    check(get("thing/build/out") == b"not saved" and "thing: there is a folder there" in out, "a folder with unsaved files isn't replaced", out)

    put("grows", "small")
    turn(bash("rm grows"), prompt="remove")
    with open(f"{ws}/grows", "wb") as f:
        f.truncate(60 << 20)
    out = ax("undo")
    check(os.path.getsize(f"{ws}/grows") == 60 << 20 and "grows: what is there now isn't saved" in out,
          "a file too big to save isn't replaced", out)
    out = ax("restore")
    check("not saved" in out and "  grows" in out and "  build" not in out.split("not saved")[0], "what isn't saved is listed", out)


def test_links_out():
    """A folder is replaced by a link out of the project after a turn."""
    outside = os.path.join(work, "outside")
    os.makedirs(outside)
    with open(f"{outside}/a", "w") as f:
        f.write("outside")
    put("dir/a", "1")
    put("dir/b", "1")
    turn(bash("echo 2 > dir/a; rm dir/b; echo c > dir/c"))
    shutil.rmtree(f"{ws}/dir")
    os.symlink(outside, f"{ws}/dir")
    ax("undo")
    for id, _ in ids()[:3]:
        ax("restore", id, "-y")
    check(os.listdir(outside) == ["a"] and open(f"{outside}/a").read() == "outside", "nothing outside the project is changed",
          str(os.listdir(outside)))


def test_unusual_projects():
    put("a", "1")
    put("node_modules/m/index.js", "x")
    put(".gitignore", "*.log\nlogs/\n")
    put("x.log", "log")
    put("logs/y", "y")
    put("locked", "can't read", 0o000)
    os.mkfifo(f"{ws}/fifo")
    out = turn(bash("echo 2 > a; rm x.log"))
    check("can't be undone" not in out, "a file that can't be read doesn't stop the rest from being saved", out)
    ax("undo")
    check(get("a") == b"1" and get("x.log") == b"log", "folders without git work, with their .gitignore")
    out = ax("restore")
    check(all(f"  {p}\n" in out for p in ("node_modules", "logs", "locked")), "what isn't saved is listed there too", out)
    os.chmod(f"{ws}/locked", 0o644)

    api = Api([bash("echo hi"), "done"])
    p = subprocess.run([AX, "-y", "--no-save", "hi"], cwd=home, env=api.env, stdin=subprocess.DEVNULL, capture_output=True, text=True)
    check(p.returncode == 0 and "home folder" in p.stdout and p.stdout.count("can't be undone") == 1,
          "it says once that it doesn't work in the home folder", p.stdout)

    shutil.rmtree(f"{home}/.pikachu/undo")
    turn(bash("echo 3 > a"), "--no-undo")
    check(not os.path.exists(f"{home}/.pikachu/undo"), "--no-undo saves nothing")


def test_subfolders():
    repo()
    put("top", "1")
    put("sub/a", "1")
    turn(bash("echo 2 > ../top; echo 2 > a"), cwd=f"{ws}/sub")
    out = ax("undo", cwd=f"{ws}/sub")
    check(get("top") == b"1" and get("sub/a") == b"1", "the whole repository is covered from a folder in it", out)
    put("only/a", "1")
    turn(bash("rm a"), cwd=f"{ws}/only")
    turn(bash("echo x > new"), cwd=f"{ws}/only")
    ax("undo", cwd=f"{ws}/only")
    check(os.path.isdir(f"{ws}/only"), "the folder ax runs in stays, even if it is empty")


def test_root_changes():
    repo()
    put("top", "t")
    put("sub/b", "b")
    git("add", "-A")
    git("commit", "-qm", "1")
    turn(bash("cd ..; rm -rf .git top; echo 2 > sub/b"), cwd=f"{ws}/sub")
    out = ax("undo", cwd=f"{ws}/sub")
    check(get("top") == b"t" and get("sub/b") == b"b" and f"saved for {ws}," in out,
          "a turn that deleted .git can be undone from the subfolder it ran in", out)
    out = ax("redo", cwd=f"{ws}/sub")
    check(not has("top") and get("sub/b") == b"2\n", "and redone", out)
    out = ax("restore", cwd=f"{ws}/sub")
    check("after bash cd .." in out, "its saves are listed there too", out)
    ax("undo", cwd=f"{ws}/sub")
    check(has("top"), "and it can be undone again")
    turn(bash("echo 3 > b"), cwd=f"{ws}/sub")
    out = ax("undo", cwd=f"{ws}/sub")
    check(get("sub/b") == b"b" and has("top") and "saved for" not in out, "after another turn, that is the one to undo", out)

    put("inner/a", "1")
    turn(bash("echo 2 > a; git -C .. init -q"), cwd=f"{ws}/inner")
    out = ax("undo", cwd=f"{ws}/inner")
    check(get("inner/a") == b"1", "a turn that made a repository around the folder can be undone", out)

    # Saves for a folder above are only used if the last turn from this folder is there.
    put("own/a", "1")
    repo(f"{ws}/own")
    turn(bash("echo 2 > a"), cwd=f"{ws}/own")
    put("outer", "1")
    turn(bash("echo 2 > outer"))
    out = ax("undo", cwd=f"{ws}/own")
    check(get("own/a") == b"1" and get("outer") == b"2\n", "turns from other folders aren't undone instead", out)
    put("other/a", "1")
    repo(f"{ws}/other")
    ax("undo", cwd=f"{ws}/other", code=1)
    check(get("outer") == b"2\n", "nor if there is no turn from this folder")


def test_git_variables():
    repo()
    put("a", "1")
    for i, env in enumerate(({"GIT_WORK_TREE": ws}, {"GIT_WORK_TREE": ws, "GIT_DIR": f"{ws}/.git"})):
        shutil.rmtree(f"{home}/.pikachu", ignore_errors=True)
        out = turn(bash("echo 2 > a"), env=env)
        check("can't be undone" not in out, f"the first save works with {' and '.join(env)} set", out)
        ax("undo", env=env)
        check(get("a") == b"1", "and so does undo")

    # Ones for another repository don't matter, whether or not anything has been saved yet.
    other = os.path.join(work, "dotfiles")
    os.makedirs(other)
    repo(other)
    with open(f"{other}/theirs", "w") as f:
        f.write("theirs")
    put("sub/b", "1")
    put("nested/c", "1")
    repo(f"{ws}/nested")
    both = {"GIT_DIR": f"{other}/.git", "GIT_WORK_TREE": other, "GIT_INDEX_FILE": f"{other}/.git/index"}
    for env in (both, {"GIT_DIR": f"{other}/.git"}, {"GIT_DIR": f"{ws}/.git", "GIT_WORK_TREE": ws}):
        shutil.rmtree(f"{home}/.pikachu", ignore_errors=True)
        for when in ("first", "later"):
            out = turn(bash("echo 2 > b; echo 2 > ../a; echo 2 > ../nested/c"), cwd=f"{ws}/sub", env=env)
            ax("undo", cwd=f"{ws}/sub")  # without them, so it has to be the same project
            check([get("a"), get("sub/b"), get("nested/c")] == [b"1"] * 3 and open(f"{other}/theirs").read() == "theirs",
                  f"the {when} turn is undone with {' and '.join(env)} set", out)


def test_case_changes():
    if not os.path.exists(work.upper()):
        return print("skipped: this disk doesn't ignore case")
    repo()
    put(".gitignore", "*/cache/\n")
    put("README.md", "r")
    put("Src/Deep/a", "a")
    put("Src/cache/x", "x")
    put("Keep.txt", "k")
    git("add", "-A")
    git("commit", "-qm", "1")

    def names(): return sorted(os.path.relpath(os.path.join(d, f), ws) for d, dirs, files in os.walk(ws) if ".git" not in d
                               for f in files if f != ".gitignore")
    before = names()
    out = turn(bash("mv README.md readme.md; mv Src src; mv src/Deep src/deep; echo 2 > Keep.txt"))
    after = names()
    check(after == ["Keep.txt", "readme.md", "src/cache/x", "src/deep/a"], "only the case of some names changed", str(after))
    out = ax("undo")
    check(names() == before and get("README.md") == b"r" and get("Src/Deep/a") == b"a" and get("Src/cache/x") == b"x",
          "names get their case back, also of a folder with ignored files in it", f"{names()}\n{out}")
    out = ax("redo")
    check(names() == after and get("src/deep/a") == b"a", "and redo changes it again", f"{names()}\n{out}")
    ax("undo")
    turn(bash("git mv README.md Readme.MD"))
    ax("undo")
    check(names() == before and get("README.md") == b"r", "also when git knows about it", str(names()))
    out = ax("undo", code=1)
    check(names() == before and "nothing" in out, "and nothing else has changed", out)


def test_killed():
    put("a", "1")
    started = os.path.join(work, "started")
    api = Api([bash(f"echo 2 > a; touch {started}; sleep 20"), "done"])
    p = subprocess.Popen([AX, "-y", "--no-save", "hi"], cwd=ws, env=api.env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
    end = time.time() + 15
    while not os.path.exists(started) and time.time() < end:
        time.sleep(0.02)
    p.kill()
    p.wait()
    store = [f"{home}/.pikachu/undo/{s}" for s in os.listdir(f"{home}/.pikachu/undo")][0]
    open(f"{store}/index.lock", "w").close()  # as if git had been killed too
    points = ids()
    check(get("a") == b"2\n" and "changes pikachu didn't make" in points[0][1], "what a killed ax was doing is saved by the next", str(points))
    ax("restore", points[1][0], "-y")
    check(get("a") == b"1", "and can be restored")


def test_at_the_same_time():
    put("shared", "x")
    ax("restore")
    running = [subprocess.Popen([AX, "restore"], cwd=ws, env=local_env(), stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True) for _ in range(6)]
    for i in range(20):
        put(f"f{i}", str(i))
    outs = [p.communicate(timeout=60)[0] for p in running]
    check(all(p.returncode == 0 for p in running), "several can save at once", str(outs)[:1500])
    ax("restore")
    store = [f"{home}/.pikachu/undo/{s}" for s in os.listdir(f"{home}/.pikachu/undo")][0]
    check(subprocess.run(["git", "--git-dir", store, "fsck", "--strict"], capture_output=True).returncode == 0, "without harm")


def test_conversation():
    put("a", "1")
    api = Api([bash("echo 2 > a"), "done", "ok", "ok"])
    p = subprocess.run([AX, "-y"], input="change it\n/undo\nwhat now?\nand now?\n", cwd=ws, env=api.env, capture_output=True, text=True,
                       timeout=30)
    last = [json.dumps(b["messages"][-1]) for b in api.bodies]
    check(get("a") == b"1" and "1 file changed · /undo" in p.stdout and 'undid "change it"' in p.stdout,
          "/undo works in a conversation", p.stdout)
    check("The user undid file changes" in last[2] and ": a" in last[2] and "undid file" not in last[3], "and the model is told once",
          str(last))


def store():
    return next(f"{home}/.pikachu/undo/{s}" for s in os.listdir(f"{home}/.pikachu/undo") if s.startswith("my_project-"))


def saves(path=None):
    """Every save's id, the oldest first."""
    return git("--git-dir", path or store(), "log", "--reverse", "--format=%H", "refs/ax/timeline").split()


def disk(path):
    return sum(os.lstat(os.path.join(d, f)).st_blocks * 512 for d, _, files in os.walk(path) for f in files)


def sound(path=None):
    """Every object that any save needs is there, and intact."""
    p = subprocess.run(["git", "--git-dir", path or store(), "fsck", "--strict", "--full"], capture_output=True, text=True)
    return p.returncode == 0 and not any(w in p.stdout + p.stderr for w in ("missing", "error", "broken", "Could not")), p.stdout + p.stderr


with tempfile.TemporaryDirectory() as base:
    base = os.path.realpath(base)
    tests = [
        test_all_kinds_of_changes,
        test_git_is_untouched,
        test_git_mistakes,
        test_everything_deleted,
        test_own_edits_are_kept,
        test_several_turns,
        test_steps_mixed_with_other_changes,
        test_unsaved_files_are_never_lost,
        test_links_out,
        test_unusual_projects,
        test_subfolders,
        test_root_changes,
        test_git_variables,
        test_case_changes,
        test_killed,
        test_at_the_same_time,
        test_conversation,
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
