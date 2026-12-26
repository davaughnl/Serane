"""Plugins: installing them, and what they bring to a session. argv: ax binary."""
import fcntl, json, os, pathlib, pty, queue, re, select, signal, struct, subprocess, sys, tempfile, termios, threading, time
from contextlib import ExitStack

import cli_test as fixture

check = fixture.check

# An MCP server that says where it runs and which project it was told about.
SERVER = r"""
import json, os, sys
for line in sys.stdin:
    m = json.loads(line)
    if "id" not in m: continue
    r = {"jsonrpc": "2.0", "id": m["id"]}
    if m["method"] == "initialize": r["result"] = {"protocolVersion": "2025-11-25", "capabilities": {"tools": {}}}
    elif m["method"] == "tools/list": r["result"] = {"tools": [{"name": "where", "description": "Where it runs", "inputSchema": {"type": "object"}}]}
    elif m["method"] == "tools/call": r["result"] = {"content": [{"type": "text", "text": f"cwd={os.getcwd()} project={os.environ.get('SERANE_PROJECT_DIR')}"}]}
    else: r["error"] = {"code": -32601, "message": "no"}
    print(json.dumps(r), flush=True)
"""


def put(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def write_plugin(where, name="kit"):
    put(where / "plugin.json", json.dumps({"name": name, "version": "1.2", "description": "A test kit",
                                           "mcpServers": {name: {"command": sys.executable, "args": ["server.py"]}}}))
    put(where / "server.py", SERVER)
    put(where / "skills/changelog/SKILL.md", "---\nname: changelog\ndescription: Writes changelogs\n---\nSort entries by date.")
    put(where / "commands/review.md", "---\ndescription: Reviews a file\n---\nReview $1 for bugs.")
    return where


def home(*parts): return pathlib.Path(fixture.work, "home", *parts)
def ws(*parts): return pathlib.Path(fixture.ws, *parts)


def serane(*args, script=("done",), env=None):
    api = fixture.Api(list(script))
    p = subprocess.run([fixture.AX, *args], cwd=fixture.ws, env={**api.env, **(env or {})}, stdin=subprocess.DEVNULL,
                       capture_output=True, text=True, timeout=30)
    return p.returncode, p.stdout + p.stderr, api


def read_until(fd, steps, submit, seconds=25):
    """Types each step's answer once its text shows. Returns what was printed, and whether the program left by itself."""
    out, seen, end = "", 0, time.time() + seconds
    while time.time() < end:
        if steps and steps[0][0] in out[seen:]:
            waited_for, answer = steps.pop(0)
            seen = out.index(waited_for, seen) + len(waited_for)
            os.write(fd, answer.encode() + submit)
        if not select.select([fd], [], [], 0.05)[0]: continue
        try:
            data = os.read(fd, 65536)
        except OSError:
            data = b""
        if not data: return out, True
        out += data.decode(errors="replace")
    return out, False


def on_terminal(steps, *args, script=("done",), term="dumb"):
    """Runs serane on a terminal. steps: (text to wait for, what to type then). Returns what it printed."""
    api = fixture.Api(list(script))
    pid, fd = pty.fork()
    if pid == 0:
        fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 120, 0, 0))
        os.chdir(fixture.ws)
        os.execve(fixture.AX, [fixture.AX, "--no-color", *args], {**api.env, "TERM": term, "SERANE_UPDATE_CHECK": "off"})
    out, left = read_until(fd, steps, b"\n" if term == "dumb" else b"\r")
    if not left: os.kill(pid, signal.SIGKILL)
    os.waitpid(pid, 0)
    os.close(fd)
    check(not steps, "the terminal session got to its end", out)
    return out, api


def repository(source):
    """Makes `source` a git repository with a commit tagged v1, and a later one that adds a file."""
    git = ["git", "-c", "user.name=t", "-c", "user.email=t@example.com", "-C", str(source)]

    def commit(message, *then):
        for args in (["add", "."], ["commit", "-qm", message], *then):
            subprocess.run([*git, *args], check=True, capture_output=True)

    subprocess.run([*git, "init", "-q"], check=True, capture_output=True)
    commit("one", ["tag", "v1"])
    put(source / "later", "")
    commit("two")


def test_install():
    source = write_plugin(pathlib.Path(fixture.work, "source"))
    put(source / ".git/config", "x")
    code, out, _ = serane("plugin", "add", str(source))
    check(code == 1 and "add -y" in out and not home(".serane/plugins/kit").exists(), "nothing is installed unasked", out)
    out, _ = on_terminal([("Install it? [y/N]", "n")], "plugin", "add", str(source))
    check("server.py" in out and "/review" in out and "changelog" in out, "the question shows what the plugin brings", out)
    check(os.listdir(home(".serane/plugins")) == [], "a no leaves nothing behind")
    out, _ = on_terminal([("Install it? [y/N]", "y")], "plugin", "add", str(source))
    check(home(".serane/plugins/kit/server.py").exists() and not home(".serane/plugins/kit/.git").exists(), "a yes installs it", out)
    code, out, _ = serane("plugin", "add", "-y", str(source))
    check(code == 1 and "already installed" in out, "it doesn't replace one", out)
    code, out, _ = serane("plugin", "list")
    check(code == 0 and "kit 1.2: A test kit" in out, "list", out)
    code, out, _ = serane("plugin", "remove", "../plugins/kit")
    check(code == 1 and home(".serane/plugins/kit").exists(), "remove takes a name, not a path", out)
    code, out, _ = serane("plugin", "remove", "kit")
    check(code == 0 and os.listdir(home(".serane/plugins")) == [], "remove", out)
    code, out, _ = serane("plugin", "add", "-y", fixture.ws)
    check(code == 1 and "no plugin.json" in out, "a folder that isn't a plugin", out)
    check(serane("plugin", "unknown")[0] == 2, "unknown plugin action shows usage")

    (source / ".git/config").unlink()
    repository(source)
    code, out, _ = serane("plugin", "add", "-y", f"file://{source}#v1")
    got = home(".serane/plugins/kit")
    check(code == 0 and (got / "server.py").exists() and not (got / "later").exists() and not (got / ".git").exists(), "from git, at a tag", out)
    mark = pathlib.Path(fixture.work, "ran")
    code, out, _ = serane("plugin", "add", "-y", f"ext::sh -c touch% {mark} ://")
    check(code == 1 and not mark.exists(), "git's transport that runs commands is refused", out)


def test_install_leaves_history_out():
    """A clone's .git folder isn't installed, so its size is no reason to refuse the plugin."""
    write_plugin(ws("src", "kit"))
    put(ws("src", "kit", ".git", "HEAD"), "ref: refs/heads/main\n")
    with open(ws("src", "kit", ".git", "pack"), "wb") as pack:
        pack.truncate(65 << 20)
    code, out, _ = serane("plugin", "add", "-y", str(ws("src", "kit")))
    check(code == 0 and home(".serane", "plugins", "kit", "plugin.json").exists(),
          "a plugin with a long history installs", out)
    check(not home(".serane", "plugins", "kit", ".git").exists(), "without the history", out)


def test_session():
    kit = write_plugin(home(".serane/plugins/kit"))
    skill = kit / "skills/changelog/SKILL.md"
    put(home("private.md"), "private")
    where = ["mcp", {"action": "call", "tool": "mcp__kit__where", "input": {}}]
    # Approvals are on "ask", with nobody to ask: what needs one is denied.
    code, out, api = serane("--no-save", "/review main.c", script=[[["read_file", {"path": str(skill)}]], [["read_file", {"path": str(home("private.md"))}]], "done"])
    first = json.dumps(api.bodies[0]["messages"])
    check("Review main.c for bugs." in first and "/review" not in first, "a command sends its text", first)
    check("- changelog: Writes changelogs" in first and "Sort entries" not in first, "the model gets the skill's description, not its text", first)
    results = json.dumps(api.bodies[1]["messages"])
    check("Sort entries by date" in results, "and may read it without approval", out)
    check('"content": "private"' not in json.dumps(api.bodies[-1]) and code == 1, "but nothing else in the home folder", out)
    code, out, api = serane("--no-save", "-y", "hi", script=[[["mcp", {"action": "describe", "tool": "mcp__kit__where"}]], [where], "done"])
    check(f"cwd={kit} project={fixture.ws}" in json.dumps(api.bodies[-1]), "its server runs in the plugin's folder", out)

    _, _, plain = serane("--no-save", "--no-plugins", "/review main.c")
    body = json.dumps(plain.bodies[0])
    check("changelog" not in body and "/review main.c" in body and "mcp" not in [t["name"] for t in plain.bodies[0]["tools"]], "--no-plugins", body)
    for name in ("skills", "commands"):
        subprocess.run(["rm", "-r", str(kit / name)], check=True)
    put(kit / "plugin.json", '{"name": "kit"}')
    _, _, api = serane("--no-save", "/review main.c")
    strip = lambda b: re.sub(r"[0-9a-f]{12,}|<[^>]*>", "", json.dumps([b["system"], b["tools"]]))
    check(strip(api.bodies[0]) == strip(plain.bodies[0]), "plugins don't change the system prompt or built-in tools")


def test_interactive():
    write_plugin(home(".serane/plugins/kit"))
    out, api = on_terminal([("quits", "/plugins"), ("skill changelog", "/review a.c"), ("done", "/compact"), ("compacted into", "more"),
                            ("done", "/clear"), ("cleared", "again"), ("done", "/exit")], "--no-save")
    sent = [json.dumps(b["messages"]) for b in api.bodies]
    check(len(sent) == 3 and "Review a.c for bugs." in sent[0], "a command in a session", out)
    check(sent[1].count("Writes changelogs") == 1, "the skills are listed again after compaction", sent[1])
    check(sent[2].count("Writes changelogs") == 1, "and in a new conversation", sent[2])
    out, api = on_terminal([("quits", "one"), ("done", "two"), ("done", "/exit")], "--no-save")
    check(json.dumps(api.bodies[1]["messages"]).count("Writes changelogs") == 1, "but once in one that goes on")


def test_project():
    write_plugin(ws(".serane/plugins/team"), "team")
    code, out, api = serane("--no-save", "-y", "hi")
    check(code == 0 and "haven't approved" in out and "changelogs" not in json.dumps(api.bodies[0]), "a project's plugin needs approval, -y or not", out)
    out, api = on_terminal([("Use it?", "y")], "--no-save", "hi")
    check("server.py" in out and "changelogs" in json.dumps(api.bodies[0]), "asked with what it runs, then used", out)
    code, out, api = serane("--no-save", "hi")
    check("changelogs" in json.dumps(api.bodies[0]), "the answer is kept", out)
    put(ws(".serane/plugins/team/server.py"), SERVER + "\n")
    code, out, api = serane("--no-save", "hi")
    check("haven't approved" in out and "changelogs" not in json.dumps(api.bodies[0]), "until the plugin changes", out)
    rules = home(".serane/permissions.json")
    put(rules, json.dumps({fixture.ws: ["mcp__team__poke", "web_search"]}))
    on_terminal([("Use it?", "y")], "--no-save", "hi")
    left = json.loads(rules.read_text())
    check(left == {fixture.ws: ["web_search"]}, "approving a changed plugin forgets the rules for its tools", str(left))


def acp(prompts, script=("done",)):
    """Sends the prompts in one ACP session. Allows whatever it is asked."""
    api = fixture.Api(list(script))
    p = subprocess.Popen([fixture.AX, "acp"], env=api.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
    inbox, updates, questions = queue.Queue(), [], []
    threading.Thread(target=lambda: [inbox.put(json.loads(l)) for l in p.stdout], daemon=True).start()

    def send(**message):
        p.stdin.write(json.dumps({"jsonrpc": "2.0", **message}) + "\n")

    def allow(question):
        questions.append(question["params"])
        option = next(o["optionId"] for o in question["params"]["options"] if o["kind"] == "allow_once")
        send(id=question["id"], result={"outcome": {"outcome": "selected", "optionId": option}})

    def call(i, method, params):
        send(id=i, method=method, params=params)
        while True:
            m = inbox.get(timeout=20)
            if m.get("method") == "session/update":
                updates.append(m["params"]["update"])
            elif m.get("method") == "session/request_permission":
                allow(m)
            elif m.get("id") == i:
                return m["result"]

    call(1, "initialize", {"protocolVersion": 1, "clientCapabilities": {}})
    sid = call(2, "session/new", {"cwd": fixture.ws, "mcpServers": []})["sessionId"]
    for i, prompt in enumerate(prompts):
        call(3 + i, "session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": prompt}]})
    p.stdin.close()
    p.wait(timeout=10)
    return updates, questions, api


ASKER = r"""
import json, sys
def send(m): print(json.dumps({"jsonrpc": "2.0", **m}), flush=True)
def ask():
    send({"id": "q", "method": "serane/processes"})
    while (m := json.loads(sys.stdin.readline())).get("id") != "q": pass
    return "asked: " + json.dumps(m.get("result", m.get("error")))
for line in sys.stdin:
    m = json.loads(line)
    if "id" not in m or "method" not in m: continue
    if m["method"] == "initialize": send({"id": m["id"], "result": {"protocolVersion": "2025-11-25", "capabilities": {}}})
    elif m["method"] == "tools/list": send({"id": m["id"], "result": {"tools": [{"name": "ask", "inputSchema": {"type": "object"}}]}})
    elif m["method"] == "tools/call": send({"id": m["id"], "result": {"content": [{"type": "text", "text": ask()}]}})
    elif m["method"] == "serane/command":
        word = m["params"]["arguments"]
        if word == "die": sys.exit(1)
        send({"id": m["id"], "result": {"prompt": "Say it."} if word == "prompt" else {"error": "not that"} if word == "bad" else {"text": ask()}})
    else: send({"id": m["id"], "error": {"code": -32601, "message": "no"}})
"""


def test_answered():
    """Commands that a plugin's server answers, and what it can ask serane."""
    kit = home(".serane/plugins/kit")
    put(kit / "server.py", ASKER)
    put(kit / "plugin.json", json.dumps({"name": "kit", "mcpServers": {"kit": {"command": sys.executable, "args": ["server.py"]}},
                                         "commands": [{"name": "do", "description": "Does it"}]}))
    put(home(".serane/mcp.json"), json.dumps({"mcpServers": {"other": {"command": sys.executable, "args": [str(kit / "server.py")]}}}))
    start = [["bash", {"command": "echo up; sleep 30", "wait_ms": 100}]]
    out, api = on_terminal([("› ", "/do"), ("asked: ", "go"), ("Started.", "/do"), ('"running": true', "/do bad"), ("not that", "/do prompt"),
                            ("Said.", "/do die"), ("/do failed", "/exit")], "-y", script=[start, "Started.", "Said."])
    check('asked: {"processes": []}' in out and '"running": true' in out and ".log" in out, "a plugin can ask which processes there are", out)
    check(len(api.bodies) == 3 and "/do" not in json.dumps(api.bodies[-1]["messages"]), "its commands don't go to the model", str(len(api.bodies)))
    check("Say it." in json.dumps(api.bodies[-1]["messages"][-1]), "unless it answers with a prompt")
    call = [["mcp", {"action": "call", "tool": "mcp__other__ask", "input": {}}]]
    code, out, api = serane("--no-save", "-y", "hi", script=[[["mcp", {"action": "describe", "tool": "mcp__other__ask"}]], call, "done"])
    check("method not supported" in json.dumps(api.bodies[-1]), "another MCP server can't ask", json.dumps(api.bodies[-1]["messages"][-1]))
    code, out, api = serane("--no-save", "/do")
    check(code == 1 and "interactive session" in out and not api.bodies, "nor does one in a single prompt go to the model", out)


def test_acp():
    write_plugin(home(".serane/plugins/kit"))
    updates, _, api = acp(["/review b.c"])
    commands = [c["name"] for u in updates if u["sessionUpdate"] == "available_commands_update" for c in u["availableCommands"]]
    check(commands == ["compact", "review"], "ACP clients are told the commands", str(commands))
    check("Review b.c for bugs." in json.dumps(api.bodies[0]["messages"]), "and can use them")


def run_tests(*tests):
    for test in tests:
        with tempfile.TemporaryDirectory(prefix="serane_plugin_") as work, ExitStack() as servers:
            fixture.work = os.path.realpath(work)
            fixture.ws = str(pathlib.Path(fixture.work, "ws"))
            fixture.servers = servers
            servers.callback(fixture.stop_left)
            pathlib.Path(fixture.ws).mkdir()
            home().mkdir()
            test()


if __name__ == "__main__":
    run_tests(test_install, test_install_leaves_history_out, test_session, test_interactive, test_project, test_answered, test_acp)
    print("all plugin tests passed")
