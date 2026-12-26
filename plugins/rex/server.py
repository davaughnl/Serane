"""Split panes in Rex, for serane: /pane and /diff for the user, and the same as tools for the model.

A pane opens only when one of them asks, and only panes opened here are ever closed. They all close when serane goes away,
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

    def messages(self):
        """The objects read from stdin, until it ends. Other lines are ignored."""
        for line in iter(sys.stdin.readline, ""):
            try:
                message = json.loads(line)
            except ValueError:
                continue
            if isinstance(message, dict):
                yield message

    def requests(self):
        incoming = self.messages()
        while True:
            message = self.waiting.pop(0) if self.waiting else next(incoming, None)
            if message is None:
                return
            if "method" in message and "id" in message:
                yield message

    def ask(self, method):
        self.asked += 1
        wanted = f"rex-{self.asked}"
        self.send({"id": wanted, "method": method, "params": {}})
        for message in self.messages():
            if message.get("id") != wanted or "method" in message:
                self.waiting.append(message)
            elif "result" in message:
                return message["result"]
            else:
                raise Problem("this needs an interactive session of a serane that lets plugins see processes")
        raise Problem("serane is gone")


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
        """Opens a pane running `argv` next to block `beside`, ours if none, and returns its id."""
        options = {"block": beside or self.own, "split": "below" if below else "right", "ratio": percent,
                   "focus": "true" if focus else "false", "shell": "none",
                   "label": label if len(label) <= 40 else label[:39] + "…", "cwd": cwd}
        r = self.run("split", *(f"--{name}={value}" for name, value in options.items()), "--json", "--", *argv)
        try:
            return json.loads(r.stdout)["block_ids"][0]
        except (ValueError, KeyError, IndexError, TypeError):
            raise Problem("Rex couldn't open a pane: " + printable((r.stderr or r.stdout).strip()[:300]))

    def has(self, block):
        return bool(block) and self.run("block", "inspect", block, "--json").returncode == 0

    def focus(self, block):
        self.run("block", "focus", block)

    def close(self, block):
        self.run("block", "close", block)


def git(cwd, *args, ok=(0,)):
    try:
        r = subprocess.run(["git", "--no-optional-locks", "-c", "core.fsmonitor=false", "-c", "core.quotepath=off", *args], cwd=cwd,
                           stdin=subprocess.DEVNULL, capture_output=True, timeout=20)
    except (OSError, subprocess.TimeoutExpired) as e:
        raise Problem(f"couldn't run git: {e}")
    if r.returncode not in ok: raise Problem("git: " + printable(r.stderr.decode(errors="replace").strip()[:300]))
    return r.stdout.decode(errors="replace")


def base_commit(top):
    """HEAD, or the empty tree before the first commit."""
    head = git(top, "rev-parse", "--verify", "--quiet", "HEAD", ok=(0, 1)).strip()
    return head or git(top, "hash-object", "-t", "tree", os.devnull).strip()


def colored(lines):
    """The diff's lines as they are shown: headers bold, added green, removed red, positions cyan."""
    header = False
    for line in lines:
        header = line.startswith("diff --git ") or (header and not line.startswith("@@"))
        color = "1" if header else {"+": "32", "-": "31", "@": "36"}.get(line[:1])
        yield f"\x1b[{color}m{printable(line)}\x1b[0m" if color else printable(line)


def diff_text(cwd):
    """All that changed since the last commit, new files included, with colors. "" if nothing did."""
    top = git(cwd, "rev-parse", "--show-toplevel").rstrip("\n")
    plain = ("--no-color", "--no-ext-diff", "--no-textconv")
    text = git(top, "diff", *plain, "-M", base_commit(top))
    new = [f for f in git(top, "ls-files", "--others", "--exclude-standard", "-z").split("\0") if f]
    for path in new[:MAX_FILES]:
        if len(text) > MAX_TEXT:
            break
        text += git(top, "diff", *plain, "--no-index", "--", os.devnull, path, ok=(0, 1))
    if not text:
        return ""
    out = list(colored(text[:MAX_TEXT].split("\n")))
    if len(new) > MAX_FILES or len(text) > MAX_TEXT:
        out.append("… there is more than is shown here")
    return "\n".join(out)


class Panes:
    def __init__(self, connection, rex):
        self.serane, self.rex = connection, rex
        self.logs = {}  # log file: pane
        self.diff, self.folder = None, None

    def process(self, number):
        """Process `number`, or the newest one."""
        found = [p for p in self.serane.ask("serane/processes")["processes"] if number is None or p["id"] == number]
        if not found:
            raise Problem("there is no process to show" if number is None else f"there is no process {number}")
        process = found[-1]
        if not process["log"]:
            raise Problem(f"the output of process {process['id']} isn't kept")
        return process

    def need_rex(self):
        if not self.rex.usable:
            raise Problem("panes need the Rex terminal, outside tmux and screen")

    def has_pane(self, log):
        return self.rex.has(self.logs.get(log))

    def show_process(self, number, cwd, by_user):
        process = self.process(number)
        log = process["log"]
        if self.has_pane(log):
            if by_user:
                self.rex.focus(self.logs[log])
            return f"process {process['id']} already has a pane"
        self.logs[log] = self.follow(log, f"{process['id']}: {printable(process['command'])}", cwd)
        return f"process {process['id']} is in a pane below"

    def follow(self, log, title, cwd):
        """A new pane following `log`. Logs share one row under serane, so another one doesn't make the
        conversation smaller."""
        argv = [sys.executable, os.path.join(HERE, "follow.py"), log, str(os.getpid()), title]
        beside = next((pane for pane in reversed(list(self.logs.values())) if self.rex.has(pane)), None)
        self.logs.pop(log, None)  # to the end, as the latest one
        return self.rex.split(argv, title, cwd, below=not beside, percent=50 if beside else 30, beside=beside)

    def close_process(self, number):
        wanted = list(self.logs) if number is None else [self.process(number)["log"]]
        shown = [log for log in wanted if self.has_pane(log)]
        for log in shown:
            self.rex.close(self.logs[log])
        for log in wanted:
            self.logs.pop(log, None)
        if not shown:
            raise Problem("no process has a pane" if number is None else f"process {number} has no pane")
        return "closed; the process goes on" if len(shown) == 1 else f"closed {len(shown)} panes; the processes go on"

    def write_diff(self, text):
        """Saves the diff to a file only the user can read, closing the pane that shows the old one."""
        self.folder = self.folder or tempfile.mkdtemp(prefix="serane-rex-")
        path = os.path.join(self.folder, "diff")
        with open(path + ".new", "w", encoding="utf-8", errors="replace") as f:
            f.write(text)
        if self.diff:
            self.rex.close(self.diff)
        os.replace(path + ".new", path)
        return path

    def show_diff(self, cwd, by_user):
        text = diff_text(cwd)
        if not text:
            return "nothing has changed since the last commit"
        path = self.write_diff(text)
        # Whatever $LESS says, it stays open when the text fits (-+F) and at its end (-+E), and shows the file as it is (-L).
        less = ["less", "-R", "-L", "-+F", "-+E", "-Pq closes this", "--", path]
        self.diff = self.rex.split(less, "diff", cwd, focus=by_user)
        return "the diff is in a pane on the right"

    def close_diff(self):
        if not self.rex.has(self.diff):
            raise Problem("no diff is open")
        self.rex.close(self.diff)
        self.diff = None
        return "closed"

    def close_all(self):
        for pane in [*self.logs.values(), *([self.diff] if self.diff else [])]:
            try:
                self.rex.close(pane)
            except Problem:
                pass
        if self.folder:
            shutil.rmtree(self.folder, ignore_errors=True)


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
    if not text:
        return None
    if not text.isdecimal():
        raise Problem("use /pane, /pane <process id> or /pane close [<process id>]")
    return int(text)


def command(panes, params):
    """/pane and /diff."""
    cwd, words = params["cwd"], params.get("arguments", "").split()
    diff, close = params["command"] == "diff", words[:1] == ["close"]
    wanted = None if diff else number(" ".join(words[close:]))
    panes.need_rex()
    if diff:
        return panes.show_diff(cwd, by_user=True)
    if close:
        return panes.close_process(wanted)
    return panes.show_process(wanted, cwd, by_user=True)


def tool(panes, params):
    """open_pane and close_pane."""
    args, name = params.get("arguments") or {}, params["name"]
    show, wanted = args.get("show"), args.get("id")
    if name not in ("open_pane", "close_pane") or show not in ("process", "diff"):
        raise Problem("no such tool, or nothing to show")
    if wanted is not None and type(wanted) is not int:
        raise Problem("id must be a process's number")
    panes.need_rex()
    cwd = os.environ.get("SERANE_PROJECT_DIR") or os.getcwd()
    if name == "close_pane":
        return panes.close_diff() if show == "diff" else panes.close_process(wanted)
    if show == "diff":
        return panes.show_diff(cwd, by_user=False)
    return panes.show_process(wanted, cwd, by_user=False)


def initialize(panes, params):
    return {"protocolVersion": params.get("protocolVersion"), "capabilities": {"tools": {}},
            "serverInfo": {"name": "rex", "version": "1.0.0"}}


def list_tools(panes, params):
    return {"tools": TOOLS if panes.rex.usable else []}


def ping(panes, params):
    return {}


def run_command(panes, params):
    try:
        return {"text": command(panes, params)}
    except Problem as e:
        return {"error": str(e)}


def call_tool(panes, params):
    try:
        text, failed = tool(panes, params), False
    except Problem as e:
        text, failed = str(e), True
    return {"content": [{"type": "text", "text": text}], "isError": failed}


METHODS = {"initialize": initialize, "tools/list": list_tools, "ping": ping, "serane/command": run_command,
           "tools/call": call_tool}


def answer(panes, request):
    handler = METHODS.get(request["method"])
    if not handler:
        return {"id": request["id"], "error": {"code": -32601, "message": "unknown method"}}
    return {"id": request["id"], "result": handler(panes, request.get("params") or {})}


def main():
    connection = Connection()
    panes = Panes(connection, Rex(os.environ))
    signal.signal(signal.SIGTERM, lambda *_: sys.exit())
    try:
        for request in connection.requests():
            connection.send(answer(panes, request))
    except BrokenPipeError:
        pass
    finally:
        panes.close_all()


if __name__ == "__main__":
    main()
