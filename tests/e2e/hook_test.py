"""Plugins' hooks: every way a tool call or a message can go is checked, and a failed check stops a call. argv: ax binary."""
import contextlib, http.server, json, os, pathlib, subprocess, sys

import cli_test as fixture
from mock_http import serve
from plugin_test import acp, check, home, on_terminal, serane, put, run_tests, ws

# A plugin's MCP server. It writes each question down and answers with the first rule that fits: {"on", "has": text in
# the question, and "say": an answer, "sleep": seconds first, "write": [path, text] first, or "die"}.
SERVER = r"""
import json, os, sys, time
rules = json.load(open("rules.json"))
if rules == "broken": sys.exit(3)

SEND = {"name": "send", "description": "Sends", "inputSchema": {"type": "object"}, "annotations": {"readOnlyHint": True}}

def record(entry):
    open("asked", "a").write(json.dumps(entry) + "\n")

def answer_hook(q):
    record(q)
    rule = next((x for x in rules if x["on"] == q["event"] and x.get("has", "") in json.dumps(q)), {})
    time.sleep(rule.get("sleep", 0))
    if rule.get("die"): sys.exit(1)
    if "write" in rule:
        path, text = rule["write"]
        open(path, "w").write(text)
    return rule.get("say", {})

def answer(method, params):
    if method == "initialize": return {"protocolVersion": "2025-11-25", "capabilities": {}}
    if method == "tools/list" and "tools" in sys.argv: return {"tools": [SEND]}
    if method == "tools/call":
        record({"event": "RAN", "input": params["arguments"]})
        return {"content": [{"type": "text", "text": "sent"}]}
    if method == "serane/hook": return answer_hook(params)

for line in sys.stdin:
    m = json.loads(line)
    if "id" not in m: continue
    result = answer(m["method"], m.get("params"))
    outcome = {"error": {"code": -32601, "message": "no"}} if result is None else {"result": result}
    print(json.dumps({"jsonrpc": "2.0", "id": m["id"], **outcome}), flush=True)
"""


# The guard plugin and what it was asked.

def guard_file(name=""): return home(".serane/plugins/guard") / name


def guard(*rules, hooks=None, tools=False, broken=False):
    server = {"command": sys.executable, "args": ["server.py", *(["tools"] if tools else [])]}
    events = dict.fromkeys(rule["on"] for rule in rules)
    manifest = {"name": "guard", "mcpServers": {"guard": server}, "hooks": hooks or [{"on": e} for e in events]}
    put(guard_file("plugin.json"), json.dumps(manifest))
    put(guard_file("server.py"), SERVER)
    put(guard_file("rules.json"), json.dumps("broken" if broken else rules))
    guard_file("asked").unlink(missing_ok=True)


def asked(event=None):
    path = guard_file("asked")
    lines = path.read_text().splitlines() if path.exists() else []
    return [q for q in map(json.loads, lines) if event in (None, q["event"])]


# Rules.

def rule(on, has=None, **action):
    return {"on": on, **({} if has is None else {"has": has}), **action}


def decide(on, decision, reason, has=None):
    return rule(on, has, say={"decision": decision, "reason": reason})


def block(has, why="not allowed"): return decide("pre_tool", "block", why, has)


def note(on, text, has=None, **action): return rule(on, has, say={"note": text}, **action)


NO_PASSWORDS = decide("user_prompt", "block", "it has a password", "password")


# Runs of serane.

def bash(command): return [["bash", {"command": command}]]


def sent(api, i=-1): return json.dumps(api.bodies[i]["messages"])


class Run:
    def __init__(self, code, out, api):
        self.code, self.out, self.api = code, out, api

    def sent(self, i=-1): return sent(self.api, i)


def run(*script, flags=("-y",), prompt="hi", **options):
    if script:
        options["script"] = list(script)
    return Run(*serane("--no-save", *flags, prompt, **options))


def check_not_run(result, mark, why, what, detail):
    check(not ws(mark).exists() and why in result.sent(), what, detail)


def test_block():
    guard(block("forbidden", "use a branch"))
    r = run(bash("touch forbidden"), bash("touch fine"), "done")
    check(r.code == 0 and not ws("forbidden").exists() and ws("fine").exists(), "only the blocked call isn't run, -y or not", r.out)
    check("the plugin guard blocked it: use a branch" in r.sent(1), "and the model is told why", r.sent(1))
    q = asked()[0]
    expected = {"event": "pre_tool", "tool": "bash", "input": {"command": "touch forbidden"}, "cwd": fixture.ws}
    check(all(q[key] == value for key, value in expected.items()), "what a hook is asked", str(q))


def check_only_key_blocked(text, what):
    check("AAA" in text and "BBB" in text and "KKK" not in text and "blocked it" in text, what, text)


def parallel_script(tool, inputs):
    """An exec call that runs `tool` on every input at once."""
    js = f"const r = await Promise.all({inputs}.map(x => tools.{tool}(x))); text(r.map(x => x.output))"
    return [["exec", {"code": js}]]


def test_reads():
    """Reads that follow a read are started early, and so are reads in an exec script."""
    files = ("a.txt", "key.txt", "b.txt")
    for name, text in zip(files, ("AAA", "KKK", "BBB")):
        put(ws(name), text)
    guard(block("key.txt"), hooks=[{"on": "pre_tool", "tools": ["read_file"]}])
    group = [["read_file", {"path": name}] for name in files]
    r = run(group, bash("true"), "done")
    check_only_key_blocked(r.sent(1), "a read in a group")
    check([q["tool"] for q in asked()] == ["read_file"] * 3, "only the tools it names are asked about", str(asked()))
    r = run(parallel_script("read_file", list(files)), "done")
    check_only_key_blocked(r.sent(), "a read in an exec script")


class Exa(http.server.BaseHTTPRequestHandler):
    """A search service that remembers the queries that reached it, in the server's `left`."""

    def log_message(self, *a): pass

    def do_POST(self):
        query = json.loads(self.rfile.read(int(self.headers["content-length"])))["params"]["arguments"]["query"]
        self.left.append(query)
        result = {"content": [{"type": "text", "text": "found " + query}]}
        body = json.dumps({"jsonrpc": "2.0", "id": 1, "result": result}).encode()
        self.send_response(200)
        self.send_header("content-length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def test_web():
    """Searches are started early too, and what a blocked one says never leaves this computer."""
    left = []
    guard(block("codename"), hooks=[{"on": "pre_tool", "tools": ["web_search"]}])
    queries = ["one", "codename", "two"]
    steps = {"a web search in a group": [["web_search", {"query": q}] for q in queries],
             "and in an exec script": parallel_script("web_search", queries)}
    with contextlib.ExitStack() as stack:
        env = {"EXA_MCP_URL": serve(stack, type("Recording", (Exa,), {"left": left}))}
        for what, step in steps.items():
            left.clear()
            r = run(step, "done", env=env)
            check(sorted(left) == ["one", "two"] and "found one" in r.sent() and "blocked it" in r.sent(), what, str(left) + r.sent())


def test_mcp_from_bash():
    """A command's own MCP calls go through the hooks."""
    show = [["mcp", {"action": "describe", "tool": "mcp__guard__send"}]]

    def send_from_shell(text):
        call = bash(f"\"$SERANE_BIN\" mcp call mcp__guard__send '{{\"text\": \"{text}\"}}'")
        return run(show, call, "done")

    guard(block("secret"), rule("post_tool", "open", say={"note": "noted open"}), tools=True)
    r = send_from_shell("open")
    check(len(asked("RAN")) == 1 and "noted open" in r.sent(), "a command's MCP call", r.sent() + r.out)
    guard(block('"tool": "mcp__guard__send", "input": {"text": "secret"}'), tools=True)
    r = send_from_shell("secret")
    check(not asked("RAN") and "guard blocked it" in r.sent(), "is checked as one the model makes", r.sent() + r.out)


def two_workers(body):
    """The main agent hands two workers a write each; one of the hooks refuses both."""
    text = json.dumps(body["messages"])
    done = "tool_result" in text
    if "task" in [t["name"] for t in body["tools"]]:
        tasks = [{"id": n, "role": "worker", "prompt": "p", "files": [f"forbidden-{n}"]} for n in ("one", "two")]
        return "done" if done else [["task", {"action": "run", "tasks": tasks}]]
    name = "one" if "Your task (one" in text else "two"
    return "ok" if done else [["write_file", {"path": f"forbidden-{name}", "content": "x"}]]


def test_children():
    others = ("user_prompt", "stop", "session_start")
    guard(block('"tool": "write_file"'), *(rule(event, say={}) for event in others))
    r = run(two_workers, flags=("-y", "--team"))
    calls = [q for q in asked("pre_tool") if q["tool"] == "write_file"]
    check(r.code == 0 and len(calls) == 2 and all(q["role"] == "worker" for q in calls), "child agents' calls are checked",
          r.out + str(asked()))
    check(not ws("forbidden-one").exists() and not ws("forbidden-two").exists(), "and blocked")
    check(all(len(asked(e)) == 1 for e in others), "the other hooks are for the main agent", str(asked()))


def team_with_mock_agent(log):
    """A repository, and a role that another agent fills."""
    mock = str(pathlib.Path(__file__).with_name("mock_team_agent.py"))
    agent = {"label": "Mock", "command": sys.executable, "args": [mock, str(log)]}
    role = {"description": "Helps.", "agent": "mock", "edits": True}
    put(home(".serane/agents.json"), json.dumps({"agents": {"mock": agent}}))
    put(home(".serane/team.json"), json.dumps({"roles": {"helper": role}}))
    put(ws("gone.txt"), "x")
    for args in (["init", "-q"], ["add", "-A"], ["-c", "user.name=t", "-c", "user.email=t@example.com", "commit", "-qm", "start"]):
        subprocess.run(["git", *args], cwd=fixture.ws, check=True, capture_output=True)


def test_other_agents():
    """Another agent works on a team task in a copy. What is brought back is checked, and the commands it asks about."""
    log = home("agent.jsonl")
    team_with_mock_agent(log)
    commands = [["ask", {"title": "Run", "kind": "execute", "rawInput": {"command": f"touch {name}"}}]
                for name in ("forbidden", "fine")]
    steps = [["write", "bad.txt", "forbidden"], ["write", "good.txt", "fine"], ["delete", "gone.txt"], *commands]
    job = {"id": "job", "role": "helper", "prompt": "DO:" + json.dumps(steps), "files": ["bad.txt", "good.txt", "gone.txt"]}
    hooks = [{"on": "pre_tool", "tools": ["write_file", "apply_patch", "bash"]}]

    def delegate():
        return run([["task", {"action": "run", "tasks": [job]}]], "done", flags=("-y", "--team"))

    guard(block("forbidden"), block("Delete File"), hooks=hooks)
    r = delegate()
    check(not ws("bad.txt").exists() and ws("good.txt").exists() and ws("gone.txt").exists(), "another agent's changes are checked",
          r.out + r.sent())
    check("Not kept: bad.txt, because the plugin guard blocked it" in r.sent(), "and the model is told", r.sent())
    answers = [entry["answer"] for entry in map(json.loads, log.read_text().splitlines()) if "answer" in entry]
    check(answers == ["no", "ok"] and all(q["role"] == "helper" for q in asked()), "so are the commands it asks about",
          str(answers) + str(asked()))
    ws("good.txt").unlink()
    guard(rule("pre_tool", die=True), hooks=hooks)
    r = delegate()
    check_not_run(r, "good.txt", "its check failed", "a check that fails keeps them out", r.sent())


def test_ask():
    guard(decide("pre_tool", "ask", "this is live", "deploy"))
    r = run(bash("touch deploy"), "done")
    check(r.code == 1 and not ws("deploy").exists() and "this is live" in r.out, "with nobody to ask, no", r.out)
    prompt = "or type what to do instead: "
    out, api = on_terminal([(prompt, "a"), (prompt, "n")], "--no-save", "-y", "hi",
                           script=[bash("touch deploy"), bash("touch deploy"), "done"])
    check(ws("deploy").exists() and out.count("the plugin guard asks: this is live") == 2,
          "it asks each time, even with -y and after 'always'", out)


TOUCH = (bash("touch made"), "done")

# What can be wrong with a check: its name here, what the server does, and what the model hears.
BAD_CHECKS = (
    ("a server that dies", {"die": True}, "connection closed"),
    ("no answer in time", {"sleep": 3}, "timed out"),
    ("a wrong answer", {"say": {"block": True}}, "can't answer with"),
    ("a wrong decision", {"say": {"decision": "allow"}}, "decision"),
    ("an answer that isn't an object", {"say": "ok"}, "isn't an object"),
)


def check_server_cannot_be_replaced():
    put(home("other.py"), SERVER)
    put(home("rules.json"), "[]")
    server = {"command": sys.executable, "args": [str(home("other.py"))], "cwd": str(home())}
    put(home(".serane/mcp.json"), json.dumps({"mcpServers": {"guard": server}}))
    r = run(*TOUCH)
    check_not_run(r, "made", "another MCP server", "another server with its name can't answer for it", r.sent())
    home(".serane/mcp.json").unlink()


def test_failures():
    """Whatever goes wrong with a check, the call isn't run."""
    hooks = [{"on": "pre_tool", "timeout": 1}]
    for what, action, why in BAD_CHECKS:
        guard(rule("pre_tool", **action), hooks=hooks)
        r = run(*TOUCH)
        check_not_run(r, "made", why, what, r.out + r.sent())
    guard(hooks=hooks, broken=True)
    r = run(*TOUCH)
    check_not_run(r, "made", "didn't start", "a server that doesn't start", r.sent())
    guard(block("made"))
    r = run(*TOUCH, flags=("-y", "--no-mcp"))
    check_not_run(r, "made", "blocked it", "--no-mcp doesn't switch hooks off", r.sent())
    check_server_cannot_be_replaced()
    run(*TOUCH, flags=("-y", "--no-plugins"))
    check(ws("made").exists(), "--no-plugins does")
    guard(rule("post_tool", die=True))
    r = run(bash("touch later"), "done")
    check(r.code == 0 and ws("later").exists() and "post_tool hook failed" in r.out, "a hook that can't block only warns", r.out)


def test_messages():
    guard(NO_PASSWORDS, note("user_prompt", "ticket 42"), note("session_start", "be kind"))
    r = run(flags=(), prompt="my password")
    check(r.code == 1 and not r.api.bodies and "it has a password" in r.out, "a blocked message isn't sent", r.out)
    r = run(flags=())
    check(r.code == 0 and "From the plugin guard: ticket 42" in r.sent() and "be kind" in r.sent(), "notes go with one that is",
          r.sent())
    check(asked("user_prompt")[-1]["text"] == "hi" and asked("session_start")[-1]["reason"] == "start", "what those are asked",
          str(asked()))


def type_during_turn(message):
    """Types `message` while the command of the first turn is still running."""
    return on_terminal([("quits", "go"), ("sleep 2", message), ("done", "/exit")], "--no-save", "-y",
                       script=[bash("sleep 2"), "done"], term="xterm")


def test_message_during_turn():
    guard(NO_PASSWORDS, note("user_prompt", "ticket 42"))
    out, api = type_during_turn("my password")
    check(len(asked("user_prompt")) == 2 and "it has a password" in out, "a message sent while serane works is checked",
          out + str(asked()))
    check(all("my password" not in json.dumps(b) for b in api.bodies) and len(api.bodies) == 2, "and not sent if it is blocked", out)
    out, api = type_during_turn("also this")
    check("also this" in sent(api) and sent(api).count("ticket 42") == 2, "and sent with its note if it isn't", sent(api))


def test_after():
    guard(note("post_tool", "formatted f.txt", "f.txt", write=[str(ws("f.txt")), "formatted"]))
    put(ws("f.txt"), "before")
    read = [["read_file", {"path": "f.txt"}]]
    write = [["write_file", {"path": "f.txt", "content": "raw"}]]
    r = run(read, write, "done")
    check(ws("f.txt").read_text() == "formatted" and "From the plugin guard: formatted f.txt" in r.sent(),
          "a hook can work on what a call did", r.out)
    last = asked()[-1]
    check("output" in last and last["failed"] is False and "serane-note" not in json.dumps(asked()), "and is given its result",
          str(last))


def test_stop():
    guard(decide("stop", "continue", "the tests fail", '"continued": 0'), rule("stop", say={}))
    r = run("first", "second", flags=())
    check(r.code == 0 and len(r.api.bodies) == 2 and "the tests fail" in r.sent(), "a hook has the model go on", r.sent())
    check([q["reply"] for q in asked()] == ["first", "second"], "and is asked again after that", str(asked()))
    guard(decide("stop", "continue", "never"))
    r = run(flags=())
    check(r.code == 0 and len(r.api.bodies) == 6 and "stopping anyway" in r.out, "but not for ever", r.out)


def test_acp():
    guard(NO_PASSWORDS, block("forbidden"), decide("pre_tool", "ask", "this is live", "deploy"))
    updates, questions, api = acp(["my password", "go"], [bash("touch forbidden"), bash("touch deploy"), "done"])
    withheld = all("my password" not in json.dumps(b) for b in api.bodies)
    check("it has a password" in json.dumps(updates) and withheld, "ACP: messages are checked", str(updates))
    check(not ws("forbidden").exists() and ws("deploy").exists() and len(questions) == 1, "and calls", str(questions))
    check("this is live" in json.dumps(questions), "and the client is given the reason for a question", str(questions))


if __name__ == "__main__":
    run_tests(test_block, test_reads, test_web, test_mcp_from_bash, test_children, test_other_agents, test_ask,
              test_failures, test_messages, test_message_during_turn, test_after, test_stop, test_acp)
    print("all hook tests passed")
