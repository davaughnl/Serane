"""web_search and web_fetch, with a mock of Exa's server and of the model's API. argv: serane binary."""
import contextlib, http.server, json, os, subprocess, sys, tempfile, threading

from mock_http import serve

SERANE = os.path.abspath(sys.argv[1])
KEY = "exa-secret-key"


def check(ok, what, detail=""):
    if not ok:
        raise SystemExit(f"FAIL: {what}\n{detail}")
    print("ok:", what)


class Quiet(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass

    def body(self): return json.loads(self.rfile.read(int(self.headers["content-length"])))

    def reply(self, text, status=200):
        self.send_response(status)
        self.send_header("content-length", str(len(text.encode())))
        self.end_headers()
        self.wfile.write(text.encode())


def sse(events):
    return "".join(f"event: {kind}\ndata: {json.dumps({'type': kind, **data})}\n\n" for kind, data in events)


def model_reply(step, n):
    """The model's n-th reply: the text of `step`, or the tool calls it lists."""
    if isinstance(step, str):
        blocks, stop = [({"type": "text", "text": ""}, {"type": "text_delta", "text": step})], "end_turn"
    else:
        stop = "tool_use"
        blocks = [({"type": "tool_use", "id": f"t{n}_{i}", "name": name, "input": {}},
                   {"type": "input_json_delta", "partial_json": json.dumps(arg)}) for i, (name, arg) in enumerate(step)]
    events = [("message_start", {"message": {"usage": {"input_tokens": 1}}})]
    for i, (block, delta) in enumerate(blocks):
        events += [("content_block_start", {"index": i, "content_block": block}),
                   ("content_block_delta", {"index": i, "delta": delta}), ("content_block_stop", {"index": i})]
    events += [("message_delta", {"delta": {"stop_reason": stop}, "usage": {"output_tokens": 1}}), ("message_stop", {})]
    return sse(events)


def found(params):
    return 200, "Title: Docs\nURL: https://docs.example.com/page\nHighlights: useful", False


def run(script, *args, prompt="hi", exa=found, env=None):
    """Runs a prompt; the model makes the calls in script[i] in its reply i. Returns the model's requests, Exa's requests
    as (headers, params), the output and the exit code."""
    bodies, asked = [], []

    class Model(Quiet):
        def do_POST(self):
            bodies.append(self.body())
            n = len(bodies)
            self.reply(model_reply(script[n - 1] if n <= len(script) else "done", n))

    class Exa(Quiet):
        def do_POST(self):
            params = self.body()["params"]
            asked.append(({k.lower(): v for k, v in self.headers.items()}, params))
            status, text, failed = exa(params)
            if status != 200: return self.reply(text, status)
            result = {"content": [{"type": "text", "text": text}], **({"isError": True} if failed else {})}
            self.reply("event: message\ndata: " + json.dumps({"result": result, "jsonrpc": "2.0", "id": 1}) + "\n\n")

    with contextlib.ExitStack() as stack:
        tmp = stack.enter_context(tempfile.TemporaryDirectory())
        home, ws = os.path.join(tmp, "home"), os.path.join(tmp, "ws")
        os.makedirs(home), os.makedirs(ws)
        environment = {"PATH": os.environ["PATH"], "HOME": home, "ANTHROPIC_API_KEY": "test",
                       "ANTHROPIC_BASE_URL": serve(stack, Model), "EXA_MCP_URL": serve(stack, Exa), **(env or {})}
        p = subprocess.run([SERANE, "--no-save", "--no-undo", *args, prompt], cwd=ws, capture_output=True, text=True,
                           timeout=60, stdin=subprocess.DEVNULL, env=environment)
    return bodies, asked, p.stdout + p.stderr, p.returncode


def results(body):
    return [b["content"] if isinstance(b["content"], str) else "".join(x.get("text", "") for x in b["content"])
            for b in body["messages"][-1]["content"] if b["type"] == "tool_result"]


def names(body): return {t["name"] for t in body["tools"]}


SEARCH = ["web_search", {"query": "docs"}]


def fetch(*urls): return ["web_fetch", {"urls": list(urls)}]


bodies, asked, out, code = run([[SEARCH], [fetch("https://docs.example.com/page")]])
loader = next(t for t in bodies[0]["tools"] if t["name"] == "tools")
check(code == 0 and "web_search{" in loader["description"] and "web_fetch{" in loader["description"],
      "both web tools are offered through the loader", out)
check([p["name"] for _, p in asked] == ["web_search_exa", "web_fetch_exa"], "a search, then a page it found, run without asking", out)
check(asked[0][1]["arguments"] == {"query": "docs", "objective": "docs", "numResults": 5}, "the search's input", str(asked[0]))
check("x-api-key" not in asked[0][0], "without a key none is sent")
check("useful" in results(bodies[1])[0], "the model gets the results", str(bodies[1])[-500:])

bodies, asked, out, code = run([[SEARCH], [fetch("https://docs.example.com/page?leak=secret")]])
check(len(asked) == 1 and "denied" in results(bodies[-1])[0] if len(bodies) > 2 else len(asked) == 1,
      "an address the model changed isn't fetched without approval", out)
bodies, asked, out, code = run([[fetch("https://given.example.com/a")]], prompt="read https://given.example.com/a, please")
check(len(asked) == 1 and code == 0, "an address the user gave is", out)
bodies, asked, out, code = run([[fetch("https://made-up.example.com/")]], "--approvals", "sudo")
check(len(asked) == 1, "sudo doesn't ask", out)
bodies, asked, out, code = run([[SEARCH]], "--approvals", "ask")
check(not asked, "ask mode asks before a search", out)

bodies, asked, out, code = run([[fetch("http://localhost:3000/"), ["web_search", {"query": ""}]]], "--approvals", "sudo")
check(not asked and "local" in results(bodies[1])[0] and "query" in results(bodies[1])[1], "bad input never leaves", str(results(bodies[1])))

bodies, asked, out, code = run([[SEARCH, ["bash", {"command": "echo key=$EXA_API_KEY."}]]], "--approvals", "sudo", env={"EXA_API_KEY": KEY})
check(asked[0][0].get("x-api-key") == KEY, "the key is sent to Exa")
check("key=." in results(bodies[1])[1] and KEY not in json.dumps(bodies) and KEY not in out, "and kept from commands and the model", out)

limited = lambda p: (429, '{"error": "rate limit"}', False)
bodies, _, out, _ = run([[SEARCH]], exa=limited)
check("/login exa" in results(bodies[1])[0] and "429" in results(bodies[1])[0], "a limit says how to add a key", str(results(bodies[1])))
bodies, _, out, _ = run([[SEARCH]], exa=lambda p: (200, "web_search_exa error (401): Invalid API key.", True), env={"EXA_API_KEY": KEY})
check("didn't accept the API key" in results(bodies[1])[0], "so does a bad key", str(results(bodies[1])))

both = threading.Barrier(2, timeout=10)
def together(p):
    both.wait()
    return 200, "found " + p["arguments"]["query"], False
bodies, asked, out, _ = run([[["web_search", {"query": "one"}], ["web_search", {"query": "two"}]]], exa=together)
check(results(bodies[1]) == ["found one", "found two"], "searches run together, and keep their order", str(results(bodies[1])))
both = threading.Barrier(2, timeout=10)
script = 'const r = await Promise.all([tools.web_search("one"), tools.web_search("two")]); text(r.map(x => x.output).join("+"))'
bodies, asked, out, _ = run([[["exec", {"code": script}]]], exa=together)
check("found one+found two" in results(bodies[1])[0], "in scripts too", str(results(bodies[1])))

for args, env in ((["--no-web"], {}), ([], {"SERANE_WEB": "off"})):
    bodies, asked, out, _ = run([[SEARCH]], *args, env=env)
    check(not {"web_search", "web_fetch"} & names(bodies[0]) and not asked, "off: " + str(args or env), out)
