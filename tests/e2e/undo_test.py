"""Saving and restoring files, against a mock API. argv: ax binary, and optionally the tests to run."""
import http.server, json, os, shutil, stat, subprocess, sys, tempfile, time
from contextlib import ExitStack

from mock_http import serve

AX = os.path.abspath(sys.argv[1])


def check(ok, what, detail=""):
    if not ok:
        raise SystemExit(f"FAIL: {what}\n{detail}")
    print("ok:", what)


def bash(*commands): return [["bash", {"command": c}] for c in commands]


def reply_events(n, step):
    """The stream for reply number n: `step` is its text, or a list of [tool, input] calls."""
    text = isinstance(step, str)
    if text:
        blocks = [({"type": "text", "text": ""}, {"type": "text_delta", "text": step})]
    else:
        blocks = [({"type": "tool_use", "id": f"t{n}_{i}", "name": name, "input": {}},
                   {"type": "input_json_delta", "partial_json": json.dumps(arg)}) for i, (name, arg) in enumerate(step)]
    yield "message_start", {"message": {"usage": {"input_tokens": 1}}}
    for i, (block, delta) in enumerate(blocks):
        yield "content_block_start", {"index": i, "content_block": block}
        yield "content_block_delta", {"index": i, "delta": delta}
        yield "content_block_stop", {"index": i}
    yield "message_delta", {"delta": {"stop_reason": "end_turn" if text else "tool_use"}, "usage": {"output_tokens": 1}}
    yield "message_stop", {}


class Api:
    """Answers request i with script[i] (the last one repeats)."""

    def __init__(self, project, script):
        self.bodies = []
        api = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a): pass

            def do_POST(self):
                api.bodies.append(json.loads(self.rfile.read(int(self.headers["content-length"]))))
                n = len(api.bodies)
                events = reply_events(n, script[min(n, len(script)) - 1])
                out = "".join(f"event: {e}\ndata: {json.dumps({'type': e, **d})}\n\n" for e, d in events).encode()
                self.send_response(200)
                self.send_header("content-length", str(len(out)))
                self.end_headers()
                self.wfile.write(out)

        self.env = {**project.local_env(), "ANTHROPIC_API_KEY": "test",
                    "ANTHROPIC_BASE_URL": serve(project.servers, Handler)}


class Project:
    """One test's scratch space: a home, the folder "my project", and the API servers it starts."""

    def __init__(self, work, servers):
        self.work, self.servers = work, servers
        self.home, self.ws = os.path.join(work, "home"), os.path.join(work, "my project")
        self.undo_dir = f"{self.home}/.serane/undo"
        os.makedirs(self.home)
        os.makedirs(self.ws)

    # Files, by their names in the project.

    def path(self, name): return os.path.join(self.ws, name)

    def has(self, name): return os.path.lexists(self.path(name))

    def put(self, name, data="", mode=None):
        path = self.path(name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data if isinstance(data, bytes) else data.encode())
        if mode is not None:
            os.chmod(path, mode)

    def put_all(self, files):
        for name, data in files.items():
            self.put(name, data)

    def get(self, name):
        with open(self.path(name), "rb") as f:
            return f.read()

    def tree(self, skip=(".git",)):
        """Everything in the project: type, permissions and content."""
        out = {}
        for d, dirs, files in os.walk(self.ws):
            dirs[:] = [x for x in dirs if x not in skip]
            for name in files + [x for x in dirs if os.path.islink(os.path.join(d, x))]:
                p = os.path.join(d, name)
                st = os.lstat(p)
                link = stat.S_ISLNK(st.st_mode)
                data = os.readlink(p) if link else open(p, "rb").read()
                out[os.path.relpath(p, self.ws)] = (stat.S_IFMT(st.st_mode), 0 if link else stat.S_IMODE(st.st_mode), data)
        return out

    # git, run without the user's configuration.

    def git(self, *args, cwd=None):
        env = {"PATH": os.environ["PATH"], "HOME": self.home, "GIT_CONFIG_NOSYSTEM": "1"}
        return subprocess.run(["git", *args], cwd=cwd or self.ws, env=env, capture_output=True, text=True, check=True).stdout

    def repo(self, cwd=None):
        self.git("init", "-q", cwd=cwd)
        self.git("config", "user.name", "t", cwd=cwd)
        self.git("config", "user.email", "t@example.com", cwd=cwd)

    def commit(self, message):
        self.git("add", "-A")
        self.git("commit", "-qm", message)

    # Running ax.

    def local_env(self, extra=None):
        return {"PATH": os.environ["PATH"], "HOME": self.home, **(extra or {})}

    def api(self, script): return Api(self, script)

    def run(self, *args, env, cwd=None, **options):
        if "input" not in options:
            options["stdin"] = subprocess.DEVNULL
        return subprocess.run([AX, *args], cwd=cwd or self.ws, env=env, capture_output=True, text=True, **options)

    def turn(self, calls, *args, prompt="do it", cwd=None, env=None):
        """One prompt that runs the tool `calls` without asking."""
        api = self.api([calls, "done"])
        p = self.run("-y", "--no-save", *args, prompt, cwd=cwd, env={**api.env, **(env or {})}, timeout=60)
        check(p.returncode == 0, f"turn: {prompt}", p.stdout + p.stderr)
        return p.stdout + p.stderr

    def ax(self, *args, cwd=None, code=0, env=None):
        p = self.run(*args, cwd=cwd, env=self.local_env(env), timeout=60)
        out = p.stdout + p.stderr
        if p.returncode != code:
            raise SystemExit(f"FAIL: ax {' '.join(args)} exited {p.returncode}\n{out}")
        return out

    # What has been saved.

    def ids(self):
        """The saves that `ax restore` lists, the newest first, as (id, rest of the line)."""
        lines = [line.split("  ", 1) for line in self.ax("restore").splitlines()]
        return [(parts[0], parts[1]) for parts in lines if len(parts) == 2 and len(parts[0]) == 8]

    def stores(self): return [f"{self.undo_dir}/{s}" for s in os.listdir(self.undo_dir)]

    def store(self):
        """The save store of the project folder itself."""
        return next(s for s in self.stores() if os.path.basename(s).startswith("my_project-"))


def changed(before, now):
    """The entries of two trees that differ, for a failure message."""
    return str({k: (before.get(k), now.get(k)) for k in {*before, *now} if before.get(k) != now.get(k)})


def fsck(store):
    return subprocess.run(["git", "--git-dir", store, "fsck", "--strict"], capture_output=True, text=True)


def put_awkward_files(p):
    """Content and names that a careless save would alter."""
    p.put_all({"crlf.txt": "one\r\ntwo\r\n", "f.x": "lower\n", "bad.u": "not utf-16", "binary": bytes(range(256)) * 50,
               "empty": "", "dir/a": "a", "dir/deep/b": "b", "becomes-dir": "file", 'odd "name"\n\twith ünï': "odd",
               "-dash": "dash", "ignored/big": "x"})
    for name, data, mode in (("run.sh", "#!/bin/sh\n", 0o755), ("private", "p", 0o640), ("readonly", "r", 0o444),
                             (".env", "KEY=secret\n", 0o600)):
        p.put(name, data, mode)
    os.symlink("dir/a", p.path("link"))
    os.symlink("/nonexistent", p.path("dangling"))
    os.makedirs(p.path("nested/sub"))
    p.repo(p.path("nested"))
    p.put_all({"nested/inner": "inner", "nested/.gitignore": "secret", "nested/secret": "s"})


BREAK_EVERYTHING = (
    "printf 'X\\r\\n' > crlf.txt; echo UP > f.x; echo z > bad.u; rm binary empty .env; chmod 644 run.sh private",
    "rm -f readonly && echo w > readonly; rm -rf dir; echo f > dir; rm becomes-dir; mkdir becomes-dir; echo n > becomes-dir/n",
    "rm link dangling ./-dash odd*; echo l > link; ln -s x new-link; echo new > new; mkdir -p x/y; echo z > x/y/z",
    "rm nested/secret; echo changed > nested/inner; echo more > nested/sub/more")


def test_all_kinds_of_changes(p):
    p.repo()
    ran = os.path.join(p.work, "filter-ran")
    with open(os.path.join(p.home, ".gitconfig"), "w") as f:
        f.write(f'[filter "evil"]\n\tclean = touch {ran}; tr a-z A-Z\n\tsmudge = touch {ran}; cat\n\trequired = true\n'
                "[core]\n\tautocrlf = true\n")
    p.put(".gitattributes", "* text=auto\n*.x filter=evil\n*.u working-tree-encoding=UTF-16\n$Id$ ident\n")
    p.put(".gitignore", ".env\nignored/\n")
    put_awkward_files(p)
    before = p.tree()
    out = p.turn(bash(*BREAK_EVERYTHING), prompt="break everything")
    after = p.tree()
    check("files changed · serane undo" in out and after != before, "changes are counted", out)
    out = p.ax("undo")
    now = p.tree()
    check(now == before, "undo puts back every kind of change exactly, with its permissions", out + changed(before, now)[:3000])
    check('undid "break everything"' in out and not p.has("x") and "left as they are" not in out, "and says what it did", out)
    check(not os.path.exists(ran), "filters never run")
    p.ax("redo")
    now = p.tree()
    check(now == after, "redo takes it back exactly", changed(after, now)[:3000])
    p.ax("undo")
    check(p.tree() == before, "and it can be undone again")


def git_dir_state(p):
    out = {}
    for d, _, files in os.walk(f"{p.ws}/.git"):
        for f in files:
            path = os.path.join(d, f)
            out[path] = (open(path, "rb").read(), os.stat(path).st_mtime_ns)
    return out


def check_stores_are_private_and_sound(p):
    stores = p.stores()
    check(all(stat.S_IMODE(os.stat(s).st_mode) == 0o700 for s in [p.undo_dir, *stores]), "only the user can read what is saved")
    for s in stores:
        result = fsck(s)
        check(result.returncode == 0 and "missing" not in result.stdout + result.stderr, "it is a sound git repository",
              result.stderr)
    api = p.api([[["read_file", {"path": stores[0] + "/root"}]], "done"])
    result = p.run("--no-save", "hi", env=api.env)
    check("denied" in result.stdout, "the model must ask to read it", result.stdout)


def test_git_is_untouched(p):
    p.repo()
    p.put_all({"a": "1\n", "staged": "1\n"})
    p.git("add", ".")
    p.git("commit", "-qm", "one")
    p.put("staged", "2\n")
    p.git("add", "staged")
    p.put("a", "2\n")
    for hook in ("post-index-change", "reference-transaction"):
        p.put(f".git/hooks/{hook}", f"#!/bin/sh\ntouch {p.work}/hook-ran\n", 0o755)

    before = git_dir_state(p)
    p.turn([["write_file", {"path": "new", "content": "x"}]])
    p.ax("undo")
    p.ax("redo")
    p.ax("restore", p.ids()[-1][0], "-y")
    now = git_dir_state(p)
    check(now == before and not os.path.exists(f"{p.work}/hook-ran"),
          "the project's .git is never written, not even its index, and its hooks don't run",
          str([k for k in {*before, *now} if before.get(k) != now.get(k)]))
    check_stores_are_private_and_sound(p)


def test_git_mistakes(p):
    p.repo()
    p.put("a", "1\n")
    p.git("add", ".")
    p.git("commit", "-qm", "one")
    p.git("branch", "other")
    p.put("a", "2\n")
    p.git("commit", "-qam", "two")
    head = p.git("rev-parse", "HEAD").strip()
    p.put_all({"a": "uncommitted work\n", "untracked": "u"})
    p.turn(bash("git reset -q --hard HEAD~1; git clean -qfd; git branch -D other"))
    check(p.get("a") == b"1\n" and not p.has("untracked"), "git discarded uncommitted work")
    out = p.ax("undo")
    check(p.get("a") == b"uncommitted work\n" and p.get("untracked") == b"u", "undo brings it back", out)
    check(head[:12] in out and "branch other was at" in out and "is gone" in out, "and says which branches moved or are gone", out)
    check(p.git("rev-parse", "HEAD").strip() != head and "other" not in p.git("branch"), "without changing them")


def test_everything_deleted(p):
    p.repo()
    p.put("src/a", "a")
    p.put(".env", "e", 0o600)
    before = p.tree()
    p.turn(bash("rm -rf ./* ./.[!.]*"))
    check(os.listdir(p.ws) == [], "the whole project was deleted")
    p.ax("undo")
    check(p.tree() == before, "its files come back, even without its .git")


def check_mistake_can_be_restored(p):
    """A change the user made by mistake."""
    p.put("precious", "before")
    p.ax("restore")
    os.remove(p.path("precious"))
    points = p.ids()
    check("changes serane didn't make" in points[0][1], "changes serane didn't make are saved too", str(points))
    p.ax("restore", points[1][0], "-y")
    check(p.get("precious") == b"before", "so the user's own mistakes can be undone")
    check("there is no save" in p.ax("restore", "ffffffff", "-y", code=1), "an unknown save is an error")


def test_own_edits_are_kept(p):
    p.put_all({"a": "1", "b": "1", "c": "1"})
    p.turn(bash("echo 2 > a; echo 2 > b; rm c; echo new > d"), prompt="first")
    p.put_all({"a": "mine", "d": "mine too"})

    def kept(): return p.get("a") == b"mine" and p.get("d") == b"mine too"

    out = p.ax("undo")
    check(kept() and p.get("b") == b"1" and p.get("c") == b"1" and "2 files left as they are" in out and
          "a: it has also been changed" in out, "files changed since are kept", out)
    first = p.ids()[-1][0]
    out = p.ax("restore", first, code=1)
    check("this changes 2 files" in out and "needs a terminal" in out and p.get("a") == b"mine", "restore asks first", out)
    p.ax("restore", first, "-y")
    check(p.get("a") == b"1" and not p.has("d"), "restore goes back to a whole earlier state")
    out = p.ax("undo")
    check(kept() and "restore" in out, "and undo takes a restore back", out)
    check_mistake_can_be_restored(p)


def check_one_turn_at_a_time(p):
    for i in "123":
        p.turn(bash(f"printf {i} > a"), prompt=f"turn {i}")
    p.ax("undo")
    out = p.ax("undo")
    check(p.get("a") == b"1" and '"turn 2"' in out, "undo goes back one turn at a time", out)
    p.ax("redo")
    check(p.get("a") == b"2", "redo takes back one undo")
    p.ax("redo")
    check(p.get("a") == b"3" and "nothing to redo" in p.ax("redo", code=1), "until there are none")


def test_several_turns(p):
    p.put("a", "0")
    check_one_turn_at_a_time(p)
    p.ax("undo")
    p.turn(bash("printf x > b"), prompt="other")
    check("nothing to redo" in p.ax("redo", code=1), "a new turn ends redo")
    for _ in range(3):
        p.ax("undo")
    check(p.get("a") == b"0" and "nothing to undo" in p.ax("undo", code=1), "back to the start")

    p.turn(bash("printf 5 > a"), prompt="five")
    p.turn(bash("printf x > c"), prompt="six")
    os.remove(p.path("c"))
    out = p.ax("undo")
    check('"five"' in out and p.get("a") == b"0", "turns with nothing left to undo are skipped", out)


class SlowReply(list):
    """Tool calls that, as the reply is being made, wait and then change a file behind serane's back."""

    def __init__(self, project, calls):
        super().__init__(calls)
        self.project = project

    def __iter__(self):  # making the reply takes a real model at least this long
        time.sleep(0.5)  # the save after the first change goes on meanwhile
        self.project.put("a", "someone else")
        return super().__iter__()


def test_steps_mixed_with_other_changes(p):
    """Something else changes a file between two of the turn's changes to it."""
    p.put_all({"a": "0", "b": "0"})
    api = p.api([bash("printf 1 > a; printf 1 > b"), SlowReply(p, bash("printf 2 > a")), "done"])
    subprocess.run([AX, "-y", "--no-save", "mix"], cwd=p.ws, env=api.env, stdin=subprocess.DEVNULL, capture_output=True,
                   timeout=30)
    out = p.ax("undo")
    check(p.get("a") == b"2" and p.get("b") == b"0" and "a: it has also been changed" in out, "that file is kept", out)


def check_unignored_files_survive(p):
    p.put_all({"data/precious": "never saved", "a": "1"})
    p.turn(bash("printf '' > .gitignore; echo 2 > a"), prompt="unignore")
    out = p.ax("undo")
    check(p.get("data/precious") == b"never saved" and p.get("a") == b"1" and "may have existed before" in out,
          "files that only stopped being ignored aren't deleted", out)
    p.ax("restore", p.ids()[-1][0], "-y")
    check(p.get("data/precious") == b"never saved", "by restore either")


def check_folder_with_unsaved_files_survives(p):
    """A file becomes a folder, which then gets something that isn't saved."""
    p.put("thing", "file")
    p.turn(bash("rm thing; mkdir thing; echo n > thing/n"), prompt="swap")
    p.put("thing/build/out", "not saved")
    out = p.ax("undo")
    check(p.get("thing/build/out") == b"not saved" and "thing: there is a folder there" in out,
          "a folder with unsaved files isn't replaced", out)


def check_big_file_survives(p):
    size = 60 << 20
    p.put("grows", "small")
    p.turn(bash("rm grows"), prompt="remove")
    with open(p.path("grows"), "wb") as f:
        f.truncate(size)
    out = p.ax("undo")
    check(os.path.getsize(p.path("grows")) == size and "grows: what is there now isn't saved" in out,
          "a file too big to save isn't replaced", out)


def test_unsaved_files_are_never_lost(p):
    p.repo()
    p.put(".gitignore", "data/\nbuild/\n")
    check_unignored_files_survive(p)
    check_folder_with_unsaved_files_survives(p)
    check_big_file_survives(p)
    out = p.ax("restore")
    check("not saved" in out and "  grows" in out and "  build" not in out.split("not saved")[0], "what isn't saved is listed", out)


def test_links_out(p):
    """A folder is replaced by a link out of the project after a turn."""
    outside = os.path.join(p.work, "outside")
    os.makedirs(outside)
    with open(f"{outside}/a", "w") as f:
        f.write("outside")
    p.put_all({"dir/a": "1", "dir/b": "1"})
    p.turn(bash("echo 2 > dir/a; rm dir/b; echo c > dir/c"))
    shutil.rmtree(p.path("dir"))
    os.symlink(outside, p.path("dir"))
    p.ax("undo")
    for save, _ in p.ids()[:3]:
        p.ax("restore", save, "-y")
    check(os.listdir(outside) == ["a"] and open(f"{outside}/a").read() == "outside", "nothing outside the project is changed",
          str(os.listdir(outside)))


def check_saved_without_git(p):
    p.put_all({"a": "1", "node_modules/m/index.js": "x", ".gitignore": "*.log\nlogs/\n", "x.log": "log", "logs/y": "y"})
    p.put("locked", "can't read", 0o000)
    os.mkfifo(p.path("fifo"))
    out = p.turn(bash("echo 2 > a; rm x.log"))
    check("can't be undone" not in out, "a file that can't be read doesn't stop the rest from being saved", out)
    p.ax("undo")
    check(p.get("a") == b"1" and p.get("x.log") == b"log", "folders without git work, with their .gitignore")
    out = p.ax("restore")
    check(all(f"  {name}\n" in out for name in ("node_modules", "logs", "locked")), "what isn't saved is listed there too", out)
    os.chmod(p.path("locked"), 0o644)


def test_unusual_projects(p):
    check_saved_without_git(p)

    api = p.api([bash("echo hi"), "done"])
    result = p.run("-y", "--no-save", "hi", cwd=p.home, env=api.env)
    check(result.returncode == 0 and "home folder" in result.stdout and result.stdout.count("can't be undone") == 1,
          "it says once that it doesn't work in the home folder", result.stdout)

    shutil.rmtree(p.undo_dir)
    p.turn(bash("echo 3 > a"), "--no-undo")
    check(not os.path.exists(p.undo_dir), "--no-undo saves nothing")


def test_subfolders(p):
    p.repo()
    p.put_all({"top": "1", "sub/a": "1"})
    sub, only = p.path("sub"), p.path("only")
    p.turn(bash("echo 2 > ../top; echo 2 > a"), cwd=sub)
    out = p.ax("undo", cwd=sub)
    check(p.get("top") == b"1" and p.get("sub/a") == b"1", "the whole repository is covered from a folder in it", out)
    p.put("only/a", "1")
    p.turn(bash("rm a"), cwd=only)
    p.turn(bash("echo x > new"), cwd=only)
    p.ax("undo", cwd=only)
    check(os.path.isdir(only), "the folder ax runs in stays, even if it is empty")


def check_deleted_git_is_undone_from_subfolder(p):
    p.repo()
    p.put_all({"top": "t", "sub/b": "b"})
    p.commit("1")
    sub = p.path("sub")
    p.turn(bash("cd ..; rm -rf .git top; echo 2 > sub/b"), cwd=sub)
    out = p.ax("undo", cwd=sub)
    check(p.get("top") == b"t" and p.get("sub/b") == b"b" and f"saved for {p.ws}," in out,
          "a turn that deleted .git can be undone from the subfolder it ran in", out)
    out = p.ax("redo", cwd=sub)
    check(not p.has("top") and p.get("sub/b") == b"2\n", "and redone", out)
    out = p.ax("restore", cwd=sub)
    check("after bash cd .." in out, "its saves are listed there too", out)
    p.ax("undo", cwd=sub)
    check(p.has("top"), "and it can be undone again")
    p.turn(bash("echo 3 > b"), cwd=sub)
    out = p.ax("undo", cwd=sub)
    check(p.get("sub/b") == b"b" and p.has("top") and "saved for" not in out, "after another turn, that is the one to undo", out)


def check_only_this_folders_turns_are_undone(p):
    """Saves for a folder above are only used if the last turn from this folder is there."""
    own, other = p.path("own"), p.path("other")
    p.put("own/a", "1")
    p.repo(own)
    p.turn(bash("echo 2 > a"), cwd=own)
    p.put("outer", "1")
    p.turn(bash("echo 2 > outer"))
    out = p.ax("undo", cwd=own)
    check(p.get("own/a") == b"1" and p.get("outer") == b"2\n", "turns from other folders aren't undone instead", out)
    p.put("other/a", "1")
    p.repo(other)
    p.ax("undo", cwd=other, code=1)
    check(p.get("outer") == b"2\n", "nor if there is no turn from this folder")


def test_root_changes(p):
    check_deleted_git_is_undone_from_subfolder(p)
    inner = p.path("inner")
    p.put("inner/a", "1")
    p.turn(bash("echo 2 > a; git -C .. init -q"), cwd=inner)
    out = p.ax("undo", cwd=inner)
    check(p.get("inner/a") == b"1", "a turn that made a repository around the folder can be undone", out)
    check_only_this_folders_turns_are_undone(p)


def check_project_variables(p):
    for env in ({"GIT_WORK_TREE": p.ws}, {"GIT_WORK_TREE": p.ws, "GIT_DIR": f"{p.ws}/.git"}):
        shutil.rmtree(f"{p.home}/.serane", ignore_errors=True)
        out = p.turn(bash("echo 2 > a"), env=env)
        check("can't be undone" not in out, f"the first save works with {' and '.join(env)} set", out)
        p.ax("undo", env=env)
        check(p.get("a") == b"1", "and so does undo")


def test_git_variables(p):
    p.repo()
    p.put("a", "1")
    check_project_variables(p)

    # Ones for another repository don't matter, whether or not anything has been saved yet.
    other = os.path.join(p.work, "dotfiles")
    os.makedirs(other)
    p.repo(other)
    with open(f"{other}/theirs", "w") as f:
        f.write("theirs")
    p.put_all({"sub/b": "1", "nested/c": "1"})
    p.repo(p.path("nested"))
    sub = p.path("sub")
    both = {"GIT_DIR": f"{other}/.git", "GIT_WORK_TREE": other, "GIT_INDEX_FILE": f"{other}/.git/index"}
    for env in (both, {"GIT_DIR": f"{other}/.git"}, {"GIT_DIR": f"{p.ws}/.git", "GIT_WORK_TREE": p.ws}):
        shutil.rmtree(f"{p.home}/.serane", ignore_errors=True)
        for when in ("first", "later"):
            out = p.turn(bash("echo 2 > b; echo 2 > ../a; echo 2 > ../nested/c"), cwd=sub, env=env)
            p.ax("undo", cwd=sub)  # without them, so it has to be the same project
            contents = [p.get(name) for name in ("a", "sub/b", "nested/c")]
            check(contents == [b"1"] * 3 and open(f"{other}/theirs").read() == "theirs",
                  f"the {when} turn is undone with {' and '.join(env)} set", out)


def names(p):
    """The project's files as spelled on disk, without git's own."""
    return sorted(os.path.relpath(os.path.join(d, f), p.ws) for d, _, files in os.walk(p.ws) if ".git" not in d
                  for f in files if f != ".gitignore")


def test_case_changes(p):
    if not os.path.exists(p.work.upper()):
        return print("skipped: this disk doesn't ignore case")
    p.repo()
    p.put_all({".gitignore": "*/cache/\n", "README.md": "r", "Src/Deep/a": "a", "Src/cache/x": "x", "Keep.txt": "k"})
    p.commit("1")
    before = names(p)
    out = p.turn(bash("mv README.md readme.md; mv Src src; mv src/Deep src/deep; echo 2 > Keep.txt"))
    after = names(p)
    check(after == ["Keep.txt", "readme.md", "src/cache/x", "src/deep/a"], "only the case of some names changed", str(after))
    out = p.ax("undo")
    check(names(p) == before and p.get("README.md") == b"r" and p.get("Src/Deep/a") == b"a" and p.get("Src/cache/x") == b"x",
          "names get their case back, also of a folder with ignored files in it", f"{names(p)}\n{out}")
    out = p.ax("redo")
    check(names(p) == after and p.get("src/deep/a") == b"a", "and redo changes it again", f"{names(p)}\n{out}")
    p.ax("undo")
    p.turn(bash("git mv README.md Readme.MD"))
    p.ax("undo")
    check(names(p) == before and p.get("README.md") == b"r", "also when git knows about it", str(names(p)))
    out = p.ax("undo", code=1)
    check(names(p) == before and "nothing" in out, "and nothing else has changed", out)


def wait_for(path, seconds):
    end = time.time() + seconds
    while not os.path.exists(path) and time.time() < end:
        time.sleep(0.02)


def test_killed(p):
    p.put("a", "1")
    started = os.path.join(p.work, "started")
    api = p.api([bash(f"echo 2 > a; touch {started}; sleep 20"), "done"])
    running = subprocess.Popen([AX, "-y", "--no-save", "hi"], cwd=p.ws, env=api.env, stdin=subprocess.DEVNULL,
                               stdout=subprocess.DEVNULL)
    wait_for(started, 15)
    running.kill()
    running.wait()
    open(f"{p.store()}/index.lock", "w").close()  # as if git had been killed too
    points = p.ids()
    check(p.get("a") == b"2\n" and "changes serane didn't make" in points[0][1], "what a killed ax was doing is saved by the next",
          str(points))
    p.ax("restore", points[1][0], "-y")
    check(p.get("a") == b"1", "and can be restored")


def test_at_the_same_time(p):
    p.put("shared", "x")
    p.ax("restore")
    running = [subprocess.Popen([AX, "restore"], cwd=p.ws, env=p.local_env(), stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, text=True) for _ in range(6)]
    for i in range(20):
        p.put(f"f{i}", str(i))
    outs = [process.communicate(timeout=60)[0] for process in running]
    check(all(process.returncode == 0 for process in running), "several can save at once", str(outs)[:1500])
    p.ax("restore")
    check(fsck(p.store()).returncode == 0, "without harm")


def test_conversation(p):
    p.put("a", "1")
    api = p.api([bash("echo 2 > a"), "done", "ok", "ok"])
    result = p.run("-y", input="change it\n/undo\nwhat now?\nand now?\n", env=api.env, timeout=30)
    out = result.stdout
    check(p.get("a") == b"1" and "1 file changed · /undo" in out and 'undid "change it"' in out,
          "/undo works in a conversation", out)
    last = [json.dumps(b["messages"][-1]) for b in api.bodies]
    check("The user undid file changes" in last[2] and ": a" in last[2] and "undid file" not in last[3], "and the model is told once",
          str(last))


def main(wanted):
    # In the order they are defined above.
    tests = [value for name, value in globals().items() if name.startswith("test_")]
    with tempfile.TemporaryDirectory() as base:
        base = os.path.realpath(base)
        for test in tests:
            if wanted and test.__name__ not in wanted:
                continue
            with ExitStack() as servers:
                test(Project(os.path.join(base, test.__name__), servers))
    print("all undo tests passed")


main(sys.argv[2:])
