"""Split panes in Rex, for pikachu: /pane and /diff for the user, and the same as tools for the model.

A pane opens only when one of them asks, and only panes opened here are ever closed. They all close when pikachu goes away,
which ends this program's input. Python 3.9 or later, with nothing else to install."""
import json, os, shutil, signal, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
MAX_FILES, MAX_TEXT = 200, 8 << 20  # of a diff


class Problem(Exception):
    """Something to tell whoever asked."""


def printable(text):
    """Without control characters, so that a file can't tell the terminal anything."""
    return "".join(c if c in "\n\t" or not (ord(c) < 32 or 127 <= ord(c) < 160) else repr(c)[1:-1] for c in text)


class Connection:
    """JSON-RPC on stdin and stdout. Requests that arrive while we wait for an answer have their turn afterwards."""

    def __init__(self):
        self.waiting, self.asked = [], 0

    def send(self, message):
        print(json.dumps({"jsonrpc": "2.0", **message}), flush=True)

    def read(self):
        while True:
            line = sys.stdin.readline()
            if not line: return None
            try: message = json.loads(line)
            except ValueError: continue
            if isinstance(message, dict): return message

    def requests(self):
        while True:
            message = self.waiting.pop(0) if self.waiting else self.read()
            if message is None: return
            if "method" in message and "id" in message: yield message

    def ask(self, method):
        self.asked += 1
        id = f"rex-{self.asked}"
        self.send({"id": id, "method": method, "params": {}})
        while True:
            message = self.read()
            if message is None: raise Problem("pikachu is gone")
            if message.get("id") != id or "method" in message: self.waiting.append(message)
            elif "result" in message: return message["result"]
            else: raise Problem("this needs an interactive session of a pikachu that lets plugins see processes")


class Rex:
    def __init__(self, env):
        self.own = env.get("REX_BLOCK", "")
        # Inside tmux or screen, the variables are those of the terminal around it.
        self.usable = bool(self.own) and not env.get("TMUX") and not env.get("STY")
        own_copy = os.path.join(env.get("REX_BIN_DIR", ""), "rex")
        self.program = own_copy if env.get("REX_BIN_DIR") and os.access(own_copy, os.X_OK) else "rex"

    def run(self, *args):
        try:
            return subprocess.run([self.program, "--timeout=5s", "--color=never", *args], stdin=subprocess.DEVNULL,
                                  capture_output=True, text=True, timeout=6)
        except (OSError, subprocess.TimeoutExpired) as e:
            raise Problem(f"couldn't run {self.program}: {e}")

    def split(self, argv, label, cwd, below=False, percent=50, focus=False, beside=None):
        label = label if len(label) <= 40 else label[:39] + "…"
        r = self.run("split", f"--block={beside or self.own}", "--split=" + ("below" if below else "right"), f"--ratio={percent}",
                     "--focus=" + ("true" if focus else "false"), "--shell=none", f"--label={label}", f"--cwd={cwd}", "--json", "--", *argv)
        try: return json.loads(r.stdout)["block_ids"][0]
        except (ValueError, KeyError, IndexError, TypeError):
            raise Problem("Rex couldn't open a pane: " + printable((r.stderr or r.stdout).strip()[:300]))

    def has(self, id): return self.run("block", "inspect", id, "--json").returncode == 0
    def focus(self, id): self.run("block", "focus", id)
    def close(self, id): self.run("block", "close", id)


def git(cwd, *args, ok=(0,)):
    try:
        r = subprocess.run(["git", "--no-optional-locks", "-c", "core.fsmonitor=false", "-c", "core.quotepath=off", *args], cwd=cwd,
                           stdin=subprocess.DEVNULL, capture_output=True, timeout=20)
    except (OSError, subprocess.TimeoutExpired) as e:
        raise Problem(f"couldn't run git: {e}")
    if r.returncode not in ok: raise Problem("git: " + printable(r.stderr.decode(errors="replace").strip()[:300]))
    return r.stdout.decode(errors="replace")


def diff_text(cwd):
    """All that changed since the last commit, new files included, with colors. "" if nothing did."""
    top = git(cwd, "rev-parse", "--show-toplevel").rstrip("\n")
    base = git(top, "rev-parse", "--verify", "--quiet", "HEAD", ok=(0, 1)).strip() or git(top, "hash-object", "-t", "tree", os.devnull).strip()
    plain = ("--no-color", "--no-ext-diff", "--no-textconv")
    text = git(top, "diff", *plain, "-M", base)
    new = [f for f in git(top, "ls-files", "--others", "--exclude-standard", "-z").split("\0") if f]
    for f in new[:MAX_FILES]:
        if len(text) > MAX_TEXT: break
        text += git(top, "diff", *plain, "--no-index", "--", os.devnull, f, ok=(0, 1))
    out, header = [], False
    for line in text[:MAX_TEXT].split("\n"):
        header = line.startswith("diff --git ") or (header and not line.startswith("@@"))
        color = "1" if header else {"+": "32", "-": "31", "@": "36"}.get(line[:1])
        out.append(f"\x1b[{color}m{printable(line)}\x1b[0m" if color else printable(line))
    if len(new) > MAX_FILES or len(text) > MAX_TEXT: out.append("… there is more than is shown here")
    return "\n".join(out) if text else ""


class Panes:
    def __init__(self, connection, rex):
        self.pikachu, self.rex = connection, rex
        self.logs = {}  # log file: pane
        self.diff, self.folder = None, None

    def process(self, id):
        """Process `id`, or the newest one."""
        found = [p for p in self.pikachu.ask("pikachu/processes")["processes"] if id is None or p["id"] == id]
        if not found: raise Problem("there is no process to show" if id is None else f"there is no process {id}")
        p = found[-1]
        if not p["log"]: raise Problem(f"the output of process {p['id']} isn't kept")
        return p

    def need_rex(self):
        if not self.rex.usable: raise Problem("panes need the Rex terminal, outside tmux and screen")

    def show_process(self, id, cwd, by_user):
        self.need_rex()
        p = self.process(id)
        pane = self.logs.get(p["log"])
        if pane and self.rex.has(pane):
            if by_user: self.rex.focus(pane)
            return f"process {p['id']} already has a pane"
        title = f"{p['id']}: {printable(p['command'])}"
        follow = [sys.executable, os.path.join(HERE, "follow.py"), p["log"], str(os.getpid()), title]
        # Logs share one row under pikachu, so another one doesn't make the conversation smaller.
        beside = next((q for q in reversed(list(self.logs.values())) if self.rex.has(q)), None)
        self.logs.pop(p["log"], None)
        self.logs[p["log"]] = self.rex.split(follow, title, cwd, below=not beside, percent=50 if beside else 30, beside=beside)
        return f"process {p['id']} is in a pane below"

    def close_process(self, id):
        self.need_rex()
        wanted = list(self.logs) if id is None else [self.process(id)["log"]]
        open = [log for log in wanted if log in self.logs and self.rex.has(self.logs[log])]
        for log in open: self.rex.close(self.logs[log])
        for log in wanted: self.logs.pop(log, None)
        if not open: raise Problem("no process has a pane" if id is None else f"process {id} has no pane")
        return "closed; the process goes on" if len(open) == 1 else f"closed {len(open)} panes; the processes go on"

    def show_diff(self, cwd, by_user):
        self.need_rex()
        text = diff_text(cwd)
        if not text: return "nothing has changed since the last commit"
        self.folder = self.folder or tempfile.mkdtemp(prefix="pikachu-rex-")  # only the user can read it
        path = os.path.join(self.folder, "diff")
        with open(path + ".new", "w", encoding="utf-8", errors="replace") as f: f.write(text)
        if self.diff: self.rex.close(self.diff)
        os.replace(path + ".new", path)
        # Whatever $LESS says, it stays open when the text fits (-+F) and at its end (-+E), and shows the file as it is (-L).
        self.diff = self.rex.split(["less", "-R", "-L", "-+F", "-+E", "-Pq closes this", "--", path], "diff", cwd, focus=by_user)
        return "the diff is in a pane on the right"

    def close_diff(self):
        self.need_rex()
        if not self.diff or not self.rex.has(self.diff): raise Problem("no diff is open")
        self.rex.close(self.diff)
        self.diff = None
        return "closed"

    def close_all(self):
        for pane in [*self.logs.values(), *([self.diff] if self.diff else [])]:
            try: self.rex.close(pane)
            except Problem: pass
        if self.folder: shutil.rmtree(self.folder, ignore_errors=True)


WHAT = {"show": {"type": "string", "enum": ["process", "diff"], "description": "A background process's live output, or the uncommitted changes"},
        "id": {"type": "integer", "description": "The process's number. Default: the newest"}}
TOOLS = [
    {"name": "open_pane", "description": "Shows the user a background process's live output, or the uncommitted changes, in a split pane "
     "next to the conversation. Only when they ask to see it. You don't get the output: use the process tool for that.",
     "inputSchema": {"type": "object", "properties": WHAT, "required": ["show"]}, "annotations": {"readOnlyHint": True}},
    {"name": "close_pane", "description": "Closes panes that open_pane opened; without an id, those of all processes. The processes go on.",
     "inputSchema": {"type": "object", "properties": WHAT, "required": ["show"]}, "annotations": {"readOnlyHint": True}},
]


def number(text):
    if not text: return None
    if not text.isdecimal(): raise Problem("use /pane, /pane <process id> or /pane close [<process id>]")
    return int(text)


def command(panes, params):
    cwd, words = params["cwd"], params.get("arguments", "").split()
    if params["command"] == "diff": return panes.show_diff(cwd, by_user=True)
    close = words[:1] == ["close"]
    id = number(" ".join(words[1:] if close else words))
    return panes.close_process(id) if close else panes.show_process(id, cwd, by_user=True)


def tool(panes, params):
    args = params.get("arguments") or {}
    opens, show, id = params["name"] == "open_pane", args.get("show"), args.get("id")
    if params["name"] not in ("open_pane", "close_pane") or show not in ("process", "diff"): raise Problem("no such tool, or nothing to show")
    if id is not None and (not isinstance(id, int) or isinstance(id, bool)): raise Problem("id must be a process's number")
    cwd = os.environ.get("PIKACHU_PROJECT_DIR") or os.getcwd()
    if show == "diff": return panes.show_diff(cwd, by_user=False) if opens else panes.close_diff()
    return panes.show_process(id, cwd, by_user=False) if opens else panes.close_process(id)


def main():
    connection = Connection()
    panes = Panes(connection, Rex(os.environ))
    signal.signal(signal.SIGTERM, lambda *_: sys.exit())
    try:
        for request in connection.requests():
            method, params = request["method"], request.get("params") or {}
            answer = {"id": request["id"]}
            if method == "initialize":
                answer["result"] = {"protocolVersion": params.get("protocolVersion"), "capabilities": {"tools": {}},
                                    "serverInfo": {"name": "rex", "version": "1.0.0"}}
            elif method == "tools/list":
                answer["result"] = {"tools": TOOLS if panes.rex.usable else []}
            elif method == "ping":
                answer["result"] = {}
            elif method == "pikachu/command":
                try: answer["result"] = {"text": command(panes, params)}
                except Problem as e: answer["result"] = {"error": str(e)}
            elif method == "tools/call":
                try: text, failed = tool(panes, params), False
                except Problem as e: text, failed = str(e), True
                answer["result"] = {"content": [{"type": "text", "text": text}], "isError": failed}
            else:
                answer["error"] = {"code": -32601, "message": "unknown method"}
            connection.send(answer)
    except BrokenPipeError:
        pass
    finally:
        panes.close_all()


if __name__ == "__main__":
    main()
