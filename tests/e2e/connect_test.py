"""Connecting providers, choosing among all their models, and building a team, from inside a session, in both interfaces.
Two providers are mocked: Lyber and Groq. argv: serane binary, and optionally one test."""
import http.server, json, os, pathlib, re, subprocess, sys, tempfile, threading, time, urllib.parse, urllib.request

from terminal_test import Terminal, check, until

KEYS = {"lyber": "lyber-good", "groq": "groq-good"}
MODELS = {"lyber": ["kimi", "ergo"], "groq": ["oss-big", "oss-small"]}
DOWN, UP, ESC = "\x1b[B", "\x1b[A", "\x1b"


class Handler(http.server.BaseHTTPRequestHandler):
    """A mock server's replies."""

    def log_message(self, *a): pass

    def reply(self, code, body, kind="application/json"):
        self.send_response(code)
        self.send_header("content-type", kind)
        self.send_header("content-length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def received(self):
        return json.loads(self.rfile.read(int(self.headers["content-length"])))


def serve(handler, **state):
    """Serves `handler`, which finds `state` on self.server."""
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    server.daemon_threads = True
    vars(server).update(state)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def address(server):
    return f"http://127.0.0.1:{server.server_port}"


def stream(name):
    """A completion that says hello from provider `name`."""
    said = {"index": 0, "delta": {"role": "assistant", "content": f"hello from {name}"}}
    done = {"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}], "usage": {"prompt_tokens": 1, "completion_tokens": 1}}
    return "".join(f"data: {json.dumps(c)}\n\n" for c in ({"choices": [said]}, done)).encode() + b"data: [DONE]\n\n"


class ProviderHandler(Handler):
    def who(self):
        name = self.path.split("/")[1]
        return name, self.headers.get("authorization") == "Bearer " + KEYS[name]

    def do_GET(self):
        name, ok = self.who()
        if not ok:
            return self.reply(401, b'{"error": {"message": "bad key"}}')
        self.reply(200, json.dumps({"data": [{"id": m} for m in MODELS[name]]}).encode())

    def do_POST(self):
        name, ok = self.who()
        self.server.asked.append((name, ok, self.received()))
        self.reply(200, stream(name), "text/event-stream")


class Providers:
    def __init__(self):
        self.asked = []
        self.server = serve(ProviderHandler, asked=self.asked)  # Terminal reads its port
        self.url = url = address(self.server)
        self.env = {"LYBER_BASE_URL": url + "/lyber", "GROQ_BASE_URL": url + "/groq", "SERANE_CACHE_WARMING": "off"}


class Session(Terminal):
    """serane in a PTY, with a home folder of its own under `tmp`."""

    def __init__(self, api, tmp, home, env=None):
        ws = os.path.join(tmp, "ws")
        os.makedirs(ws, exist_ok=True)
        self.home = pathlib.Path(tmp, home)
        self.home.mkdir(exist_ok=True)
        super().__init__(api, ws, str(self.home), args=("--no-undo",), env={**api.env, **(env or {})})
        self.settle(0.5)

    def settle(self, quiet=0.5):
        """Waits until nothing has been drawn for a while. A key sent between two questions would go to the prompt."""
        last = start = time.time()
        while time.time() - last < quiet and time.time() - start < 10:
            before = len(self.raw)
            self.pump(0.05)
            if len(self.raw) != before: last = time.time()

    def keys(self, *keys):
        for key in keys:
            self.send(key)
            self.settle(0.35)

    def seen(self, text):
        """Waits for text to have been drawn."""
        until(lambda: text.encode() in self.raw, text, pump=self.pump)

    def saved(self, name):
        return json.loads((self.home / ".serane" / name).read_text())

    def wait_for_exit(self):
        until(self.exited, "serane to exit", pump=self.pump)

    def leave(self):
        self.keys("/exit\n")
        self.wait_for_exit()


def unready_role(tmp):
    """A teammate whose provider isn't connected doesn't stop the session."""
    api = Providers()
    home = pathlib.Path(tmp, "home2", ".serane")
    home.mkdir(parents=True)
    (home / "team.json").write_text(json.dumps({"enabled": True, "roles": {
        "far": {"description": "Far.", "provider": "groq"}, "near": {"description": "Near."}}}))
    t = Session(api, tmp, "home2", env={"LYBER_API_KEY": KEYS["lyber"]})
    t.keys("hi\r")
    until(lambda: api.asked, "the request", pump=t.pump)
    task = next(x["function"]["description"] for x in api.asked[0][2]["tools"] if x["function"]["name"] == "task")
    check("near: Near." in task and "far: Far." not in task, "a teammate that isn't ready is left out, and the rest work", task)
    t.settle()
    t.send("\x04")
    t.wait_for_exit()
    check(os.WIFEXITED(t.status) and os.WEXITSTATUS(t.status) == 0, "it exits cleanly", str(t.status))


def plain(tmp):
    api = Providers()
    t = Session(api, tmp, "home3")
    t.seen("Connect a provider")
    t.keys("lyber", "\r")
    t.seen("Lyber API key")
    t.keys(KEYS["lyber"] + "\n")
    t.seen("connected Lyber")
    t.seen("Select one of Lyber's models")
    t.keys("kimi", "\r")
    t.seen("model set to kimi (Lyber)")
    check(KEYS["lyber"].encode() not in t.raw, "the plain interface doesn't show the key either")
    t.keys("hello\n")
    until(lambda: api.asked, "the message", pump=t.pump)
    check(api.asked[0][2]["model"] == "kimi", "and the model answers")
    t.seen("hello from lyber")
    t.settle()
    t.keys("/team\n")
    t.seen("Your team")
    t.keys("\r", "2")
    t.seen("What does researcher run on?")
    t.keys("\r")
    t.seen("added researcher")
    check("researcher" in t.saved("team.json")["roles"], "teammates can be added there too")
    t.keys(ESC)
    t.settle()
    t.leave()


class ExaHandler(Handler):
    """Exa's search, which takes one key."""

    def do_POST(self):
        self.received()
        self.server.keys.append(self.headers.get("x-api-key"))
        ok = self.server.keys[-1] == "exa-good"
        content = [{"type": "text", "text": "Title: Exa" if ok else "web_search_exa error (401): Invalid API key."}]
        self.reply(200, json.dumps({"jsonrpc": "2.0", "id": 1, "result": {"isError": not ok, "content": content}}).encode())


def web(tmp):
    """An Exa key for web search is checked and kept like a provider's, without switching the model."""
    api, keys = Providers(), []
    env = {"EXA_MCP_URL": address(serve(ExaHandler, keys=keys)), "LYBER_API_KEY": KEYS["lyber"]}
    t = Session(api, tmp, "home6", env=env)
    t.keys("/login exa\n")
    t.seen("Exa web search API key")
    t.keys("exa-bad\n")
    t.seen("didn't accept it")
    check(not pathlib.Path(tmp, "home6", ".serane", "keys.json").exists(), "a bad Exa key isn't saved")
    t.keys("exa-good\n")
    t.seen("connected Exa web search")
    check(keys == ["exa-bad", "exa-good"] and t.saved("keys.json") == {"EXA_API_KEY": "exa-good"}, "a good one is", str(keys))
    check(b"exa-good" not in t.raw, "without showing it")
    t.keys("/logout exa\n")
    t.seen("forgot the key for Exa web search")
    check(t.saved("keys.json") == {}, "and /logout exa forgets it")
    t.leave()


def browser(tmp):
    """Signing in to ChatGPT, whose success provider_test.py covers: stopping it, or declining, leaves the session usable."""
    api = Providers()
    t = Session(api, tmp, "home4", env={"SERANE_TEST_CHATGPT": api.url})

    def sign_in():
        t.keys("chatgpt", "\r")
        t.seen("Waiting for you to sign in to ChatGPT")

    t.seen("Connect a provider")
    sign_in()
    t.keys("\x03")
    t.seen("sign-in cancelled")
    t.raw = b""
    sign_in()
    url = re.search(rb"http://127\.0\.0\.1:\d+/api/accounts/authorize\?\S+", t.raw)[0].decode()
    asked = dict(urllib.parse.parse_qsl(urllib.parse.urlsplit(url).query))
    denial = urllib.parse.urlencode({"error": "access_denied", "state": asked["state"]})
    urllib.request.urlopen(asked["redirect_uri"] + "?" + denial, timeout=5)
    t.seen("it was declined in the browser")
    t.keys("lyber", "\r", KEYS["lyber"] + "\n")
    t.seen("connected Lyber")
    check(True, "a sign-in that is stopped or declined leaves the session usable")
    t.keys("\r")
    t.leave()


if __name__ == "__main__":
    tests = {f.__name__: f for f in (unready_role, plain, web, browser)}
    named = sys.argv[2:]
    if named:
        with tempfile.TemporaryDirectory() as tmp:
            tests[named[0]](tmp)
    else:  # they share nothing, and mostly wait
        runs = [subprocess.Popen([sys.executable, __file__, *sys.argv[1:], name]) for name in tests]
        if any([r.wait() for r in runs]): raise SystemExit("connect tests failed")
        print("all connect tests passed")
