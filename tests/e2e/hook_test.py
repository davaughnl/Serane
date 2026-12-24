"""Plugins' hooks: every way a tool call or a message can go is checked, and a failed check stops a call. argv: ax binary."""
import contextlib, http.server, json, os, pathlib, subprocess, sys

import cli_test as fixture
from mock_http import serve
from plugin_test import acp, check, home, on_terminal, pikachu, put, run_tests, ws

# Writes each question down, and answers with the first rule that fits: {"on", "has": text in the question, and
# "say": an answer, "sleep": seconds first, "write": [path, text] first, or "die"}.
SERVER = r"""
import json, os, sys, time
rules = json.load(open("rules.json"))
if rules == "broken": sys.exit(3)
for line in sys.stdin:
    m = json.loads(line)
    if "id" not in m: continue
    r = {"jsonrpc": "2.0", "id": m["id"]}
    if m["method"] == "initialize": r["result"] = {"protocolVersion": "2025-11-25", "capabilities": {}}
    elif m["method"] == "tools/list" and "tools" in sys.argv:
        r["result"] = {"tools": [{"name": "send", "description": "Sends", "inputSchema": {"type": "object"}, "annotations": {"readOnlyHint": True}}]}
    elif m["method"] == "tools/call":
        open("asked", "a").write(json.dumps({"event": "RAN", "input": m["params"]["arguments"]}) + "\n")
        r["result"] = {"content": [{"type": "text", "text": "sent"}]}
    elif m["method"] == "pikachu/hook":
        q = m["params"]
        open("asked", "a").write(json.dumps(q) + "\n")
        rule = next((x for x in rules if x["on"] == q["event"] and x.get("has", "") in json.dumps(q)), {})
        time.sleep(rule.get("sleep", 0))
        if rule.get("die"): sys.exit(1)
        if "write" in rule: open(rule["write"][0], "w").write(rule["write"][1])
        r["result"] = rule.get("say", {})
    else: r["error"] = {"code": -32601, "message": "no"}
    print(json.dumps(r), flush=True)
"""


def guard(*rules, hooks=None, tools=False, broken=False):
    where = home(".pikachu/plugins/guard")
    events = list(dict.fromkeys(r["on"] for r in rules))
    put(where / "plugin.json", json.dumps({
        "name": "guard", "mcpServers": {"guard": {"command": sys.executable, "args": ["server.py", *(["tools"] if tools else [])]}},
        "hooks": hooks or [{"on": e} for e in events]}))
    put(where / "server.py", SERVER)
    put(where / "rules.json", json.dumps("broken" if broken else rules))
    (where / "asked").unlink(missing_ok=True)


def asked(event=None):
    path = home(".pikachu/plugins/guard/asked")
    all = [json.loads(l) for l in path.read_text().splitlines()] if path.exists() else []
    return [q for q in all if event in (None, q["event"])]


def block(has, why="not allowed"): return {"on": "pre_tool", "has": has, "say": {"decision": "block", "reason": why}}
def bash(command): return [["bash", {"command": command}]]
def sent(api, i=-1): return json.dumps(api.bodies[i]["messages"])


def test_block():
    guard(block("forbidden", "use a branch"))
    code, out, api = pikachu("--no-save", "-y", "hi", script=[bash("touch forbidden"), bash("touch fine"), "done"])
    check(code == 0 and not ws("forbidden").exists() and ws("fine").exists(), "only the blocked call isn't run, -y or not", out)
    check("the plugin guard blocked it: use a branch" in sent(api, 1), "and the model is told why", sent(api, 1))
    q = asked()[0]
    check(q["event"] == "pre_tool" and q["tool"] == "bash" and q["input"] == {"command": "touch forbidden"} and q["cwd"] == fixture.ws, "what a hook is asked", str(q))


def test_reads():
    """Reads that follow a read are started early, and so are reads in an exec script."""
    put(ws("a.txt"), "AAA"), put(ws("key.txt"), "KKK"), put(ws("b.txt"), "BBB")
    guard(block("key.txt"), hooks=[{"on": "pre_tool", "tools": ["read_file"]}])
    read = [["read_file", {"path": p}] for p in ("a.txt", "key.txt", "b.txt")]
    code, out, api = pikachu("--no-save", "-y", "hi", script=[read, bash("true"), "done"])
    text = sent(api, 1)
    check("AAA" in text and "BBB" in text and "KKK" not in text and "blocked it" in text, "a read in a group", text)
    check([q["tool"] for q in asked()] == ["read_file"] * 3, "only the tools it names are asked about", str(asked()))
    js = "const r = await Promise.all(['a.txt', 'key.txt', 'b.txt'].map(p => tools.read_file(p))); text(r.map(x => x.output))"
    code, out, api = pikachu("--no-save", "-y", "hi", script=[[["exec", {"code": js}]], "done"])
    text = sent(api)
    check("AAA" in text and "BBB" in text and "KKK" not in text and "blocked it" in text, "a read in an exec script", text)


def test_web():
    """Searches are started early too, and what a blocked one says never leaves this computer."""
    left = []

    class Exa(http.server.BaseHTTPRequestHandler):
        def log_message(self, *a): pass

        def do_POST(self):
            query = json.loads(self.rfile.read(int(self.headers["content-length"])))["params"]["arguments"]["query"]
            left.append(query)
            body = json.dumps({"jsonrpc": "2.0", "id": 1, "result": {"content": [{"type": "text", "text": "found " + query}]}}).encode()
            self.send_response(200)
            self.send_header("content-length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    guard(block("codename"), hooks=[{"on": "pre_tool", "tools": ["web_search"]}])
    js = "const r = await Promise.all(['one', 'codename', 'two'].map(q => tools.web_search(q))); text(r.map(x => x.output))"
    with contextlib.ExitStack() as stack:
        env = {"EXA_MCP_URL": serve(stack, Exa)}
        for what, step in (("a web search in a group", [["web_search", {"query": q}] for q in ("one", "codename", "two")]),
                           ("and in an exec script", [["exec", {"code": js}]])):
            left.clear()
            code, out, api = pikachu("--no-save", "-y", "hi", script=[step, "done"], env=env)
            check(sorted(left) == ["one", "two"] and "found one" in sent(api) and "blocked it" in sent(api), what, str(left) + sent(api))


def test_mcp_from_bash():
    guard(block("secret"), {"on": "post_tool", "has": "open", "say": {"note": "noted open"}}, tools=True)
    show = [["mcp", {"action": "describe", "tool": "mcp__guard__send"}]]
    call = lambda what: bash(f"\"$PIKACHU_BIN\" mcp call mcp__guard__send '{{\"text\": \"{what}\"}}'")
    code, out, api = pikachu("--no-save", "-y", "hi", script=[show, call("open"), "done"])
    check(len(asked("RAN")) == 1 and "noted open" in sent(api), "a command's MCP call", sent(api) + out)
    guard({**block("secret"), "has": '"tool": "mcp__guard__send", "input": {"text": "secret"}'}, tools=True)
    code, out, api = pikachu("--no-save", "-y", "hi", script=[show, call("secret"), "done"])
    check(not asked("RAN") and "guard blocked it" in sent(api), "is checked as one the model makes", sent(api) + out)


def test_children():
    guard(block('"tool": "write_file"'), {"on": "user_prompt", "say": {}}, {"on": "stop", "say": {}}, {"on": "session_start", "say": {}})
    tasks = {"action": "run", "tasks": [{"id": n, "role": "worker", "prompt": "p", "files": [f"forbidden-{n}"]} for n in ("one", "two")]}

    def script(body):
        text = json.dumps(body["messages"])
        if "task" in [t["name"] for t in body["tools"]]:
            return "done" if "tool_result" in text else [["task", tasks]]
        name = "one" if "Your task (one" in text else "two"
        return "ok" if "tool_result" in text else [["write_file", {"path": f"forbidden-{name}", "content": "x"}]]

    code, out, api = pikachu("--no-save", "-y", "--team", "hi", script=[script])
    calls = [q for q in asked("pre_tool") if q["tool"] == "write_file"]
    check(code == 0 and len(calls) == 2 and all(q["role"] == "worker" for q in calls), "child agents' calls are checked", out + str(asked()))
    check(not ws("forbidden-one").exists() and not ws("forbidden-two").exists(), "and blocked")
    check(all(len(asked(e)) == 1 for e in ("user_prompt", "stop", "session_start")), "the other hooks are for the main agent", str(asked()))


def test_other_agents():
    """Another agent works on a team task in a copy. What is brought back is checked, and the commands it asks about."""
    log = home("agent.jsonl")
    mock = str(pathlib.Path(__file__).with_name("mock_team_agent.py"))
    put(home(".pikachu/agents.json"), json.dumps({"agents": {"mock": {"label": "Mock", "command": sys.executable, "args": [mock, str(log)]}}}))
    put(home(".pikachu/team.json"), json.dumps({"roles": {"helper": {"description": "Helps.", "agent": "mock", "edits": True}}}))
    put(ws("gone.txt"), "x")
    for args in (["init", "-q"], ["add", "-A"], ["-c", "user.name=t", "-c", "user.email=t@example.com", "commit", "-qm", "start"]):
        subprocess.run(["git", *args], cwd=fixture.ws, check=True, capture_output=True)
    steps = [["write", "bad.txt", "forbidden"], ["write", "good.txt", "fine"], ["delete", "gone.txt"],
             ["ask", {"title": "Run", "kind": "execute", "rawInput": {"command": "touch forbidden"}}],
             ["ask", {"title": "Run", "kind": "execute", "rawInput": {"command": "touch fine"}}]]
    task = {"action": "run", "tasks": [{"id": "job", "role": "helper", "prompt": "DO:" + json.dumps(steps), "files": ["bad.txt", "good.txt", "gone.txt"]}]}
    hooks = [{"on": "pre_tool", "tools": ["write_file", "apply_patch", "bash"]}]
    guard(block("forbidden"), block("Delete File"), hooks=hooks)
    code, out, api = pikachu("--no-save", "-y", "--team", "hi", script=[[["task", task]], "done"])
    check(not ws("bad.txt").exists() and ws("good.txt").exists() and ws("gone.txt").exists(), "another agent's changes are checked", out + sent(api))
    check("Not kept: bad.txt, because the plugin guard blocked it" in sent(api), "and the model is told", sent(api))
    answers = [json.loads(l)["answer"] for l in log.read_text().splitlines() if "answer" in l]
    check(answers == ["no", "ok"] and all(q["role"] == "helper" for q in asked()), "so are the commands it asks about", str(answers) + str(asked()))
    ws("good.txt").unlink()
    guard({"on": "pre_tool", "die": True}, hooks=hooks)
    code, out, api = pikachu("--no-save", "-y", "--team", "hi", script=[[["task", task]], "done"])
    check(not ws("good.txt").exists() and "its check failed" in sent(api), "a check that fails keeps them out", sent(api))


def test_ask():
    guard({"on": "pre_tool", "has": "deploy", "say": {"decision": "ask", "reason": "this is live"}})
    code, out, api = pikachu("--no-save", "-y", "hi", script=[bash("touch deploy"), "done"])
    check(code == 1 and not ws("deploy").exists() and "this is live" in out, "with nobody to ask, no", out)
    prompt = "or type what to do instead: "
    out, api = on_terminal([(prompt, "a"), (prompt, "n")], "--no-save", "-y", "hi", script=[bash("touch deploy"), bash("touch deploy"), "done"])
    check(ws("deploy").exists() and out.count("the plugin guard asks: this is live") == 2, "it asks each time, even with -y and after 'always'", out)


def test_failures():
    """Whatever goes wrong with a check, the call isn't run."""
    touch = [bash("touch made"), "done"]
    hooks = [{"on": "pre_tool", "timeout": 1}]
    for what, rule, why in (("a server that dies", {"die": True}, "connection closed"), ("no answer in time", {"sleep": 3}, "timed out"),
                            ("a wrong answer", {"say": {"block": True}}, "can't answer with"), ("a wrong decision", {"say": {"decision": "allow"}}, "decision"),
                            ("an answer that isn't an object", {"say": "ok"}, "isn't an object")):
        guard({"on": "pre_tool", **rule}, hooks=hooks)
        code, out, api = pikachu("--no-save", "-y", "hi", script=touch)
        check(not ws("made").exists() and why in sent(api), what, out + sent(api))
    guard(hooks=hooks, broken=True)
    code, out, api = pikachu("--no-save", "-y", "hi", script=touch)
    check(not ws("made").exists() and "didn't start" in sent(api), "a server that doesn't start", sent(api))
    guard(block("made"))
    code, out, api = pikachu("--no-save", "-y", "--no-mcp", "hi", script=touch)
    check(not ws("made").exists() and "blocked it" in sent(api), "--no-mcp doesn't switch hooks off", sent(api))
    put(home("other.py"), SERVER)
    put(home("rules.json"), "[]")
    put(home(".pikachu/mcp.json"), json.dumps({"mcpServers": {"guard": {"command": sys.executable, "args": [str(home("other.py"))], "cwd": str(home())}}}))
    code, out, api = pikachu("--no-save", "-y", "hi", script=touch)
    check(not ws("made").exists() and "another MCP server" in sent(api), "another server with its name can't answer for it", sent(api))
    home(".pikachu/mcp.json").unlink()
    code, out, api = pikachu("--no-save", "-y", "--no-plugins", "hi", script=touch)
    check(ws("made").exists(), "--no-plugins does")
    guard({"on": "post_tool", "die": True})
    code, out, api = pikachu("--no-save", "-y", "hi", script=[bash("touch later"), "done"])
    check(code == 0 and ws("later").exists() and "post_tool hook failed" in out, "a hook that can't block only warns", out)


def test_messages():
    guard({"on": "user_prompt", "has": "password", "say": {"decision": "block", "reason": "it has a password"}},
          {"on": "user_prompt", "say": {"note": "ticket 42"}}, {"on": "session_start", "say": {"note": "be kind"}})
    code, out, api = pikachu("--no-save", "my password")
    check(code == 1 and not api.bodies and "it has a password" in out, "a blocked message isn't sent", out)
    code, out, api = pikachu("--no-save", "hi")
    check(code == 0 and "From the plugin guard: ticket 42" in sent(api) and "be kind" in sent(api), "notes go with one that is", sent(api))
    check(asked("user_prompt")[-1]["text"] == "hi" and asked("session_start")[-1]["reason"] == "start", "what those are asked", str(asked()))


def test_message_during_turn():
    guard({"on": "user_prompt", "has": "password", "say": {"decision": "block", "reason": "it has a password"}},
          {"on": "user_prompt", "say": {"note": "ticket 42"}})
    out, api = on_terminal([("quits", "go"), ("sleep 2", "my password"), ("done", "/exit")], "--plain", "--no-save", "-y",
                           script=[bash("sleep 2"), "done"], term="xterm")
    check(len(asked("user_prompt")) == 2 and "it has a password" in out, "a message sent while pikachu works is checked", out + str(asked()))
    check(all("my password" not in json.dumps(b) for b in api.bodies) and len(api.bodies) == 2, "and not sent if it is blocked", out)
    out, api = on_terminal([("quits", "go"), ("sleep 2", "also this"), ("done", "/exit")], "--plain", "--no-save", "-y",
                           script=[bash("sleep 2"), "done"], term="xterm")
    check("also this" in sent(api) and sent(api).count("ticket 42") == 2, "and sent with its note if it isn't", sent(api))


def test_after():
    guard({"on": "post_tool", "has": "f.txt", "write": [str(ws("f.txt")), "formatted"], "say": {"note": "formatted f.txt"}})
    put(ws("f.txt"), "before")
    write = [["write_file", {"path": "f.txt", "content": "raw"}]]
    code, out, api = pikachu("-y", "hi", script=[[["read_file", {"path": "f.txt"}]], write, "done"])
    check(ws("f.txt").read_text() == "formatted" and "From the plugin guard: formatted f.txt" in sent(api), "a hook can work on what a call did", out)
    check("output" in asked()[-1] and asked()[-1]["failed"] is False and "pikachu-note" not in json.dumps(asked()), "and is given its result", str(asked()[-1]))


def test_stop():
    guard({"on": "stop", "has": '"continued": 0', "say": {"decision": "continue", "reason": "the tests fail"}}, {"on": "stop", "say": {}})
    code, out, api = pikachu("--no-save", "hi", script=["first", "second"])
    check(code == 0 and len(api.bodies) == 2 and "the tests fail" in sent(api), "a hook has the model go on", sent(api))
    check([q["reply"] for q in asked()] == ["first", "second"], "and is asked again after that", str(asked()))
    guard({"on": "stop", "say": {"decision": "continue", "reason": "never"}})
    code, out, api = pikachu("--no-save", "hi")
    check(code == 0 and len(api.bodies) == 6 and "stopping anyway" in out, "but not for ever", out)


def test_acp():
    guard({"on": "user_prompt", "has": "password", "say": {"decision": "block", "reason": "it has a password"}},
          block("forbidden"), {"on": "pre_tool", "has": "deploy", "say": {"decision": "ask", "reason": "this is live"}})
    updates, questions, api = acp(["my password", "go"], [bash("touch forbidden"), bash("touch deploy"), "done"])
    check("it has a password" in json.dumps(updates) and all("my password" not in json.dumps(b) for b in api.bodies), "ACP: messages are checked", str(updates))
    check(not ws("forbidden").exists() and ws("deploy").exists() and len(questions) == 1, "and calls", str(questions))
    check("this is live" in json.dumps(questions), "and the client is given the reason for a question", str(questions))


if __name__ == "__main__":
    run_tests(test_block, test_reads, test_web, test_mcp_from_bash, test_children, test_other_agents, test_ask, test_failures, test_messages, test_message_during_turn,
              test_after, test_stop, test_acp)
    print("all hook tests passed")
