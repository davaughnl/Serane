"""Connecting providers, choosing among all their models, and building a team, from inside a session, in both interfaces.
Two providers are mocked: Lyber and Groq. argv: pikachu binary, --pixel if it has the pixel interface, and optionally one test."""
import http.server, json, os, pathlib, re, stat, subprocess, sys, tempfile, threading, time, urllib.parse, urllib.request

from pixel_test import Terminal, check, until

PIXEL = "--pixel" in sys.argv
KEYS = {"lyber": "lyber-good", "groq": "groq-good"}
MODELS = {"lyber": ["kimi", "ergo"], "groq": ["oss-big", "oss-small"]}
DOWN, UP, ESC = "\x1b[B", "\x1b[A", "\x1b"


class Providers:
    def __init__(self):
        self.asked, self.listed = [], []
        me = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a): pass

            def reply(self, code, body, kind="application/json"):
                self.send_response(code)
                self.send_header("content-type", kind)
                self.send_header("content-length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def who(self):
                name = self.path.split("/")[1]
                return name, self.headers.get("authorization") == "Bearer " + KEYS[name]

            def do_GET(self):
                name, ok = self.who()
                me.listed.append((name, ok))
                if ok: self.reply(200, json.dumps({"data": [{"id": m} for m in MODELS[name]]}).encode())
                else: self.reply(401, b'{"error": {"message": "bad key"}}')

            def do_POST(self):
                name, ok = self.who()
                body = json.loads(self.rfile.read(int(self.headers["content-length"])))
                me.asked.append((name, ok, body))
                chunks = [{"choices": [{"index": 0, "delta": {"role": "assistant", "content": f"hello from {name}"}}]},
                          {"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}], "usage": {"prompt_tokens": 1, "completion_tokens": 1}}]
                self.reply(200, "".join(f"data: {json.dumps(c)}\n\n" for c in chunks).encode() + b"data: [DONE]\n\n", "text/event-stream")

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        url = f"http://127.0.0.1:{self.server.server_port}"
        self.env = {"LYBER_BASE_URL": url + "/lyber", "GROQ_BASE_URL": url + "/groq", "PIKACHU_CACHE_WARMING": "off"}


def settle(t, quiet):
    """Waits until nothing has been drawn for a while. A key sent between two questions would go to the prompt."""
    last = start = time.time()
    while time.time() - last < quiet and time.time() - start < 10:
        before = len(t.raw)
        t.pump(0.05)
        if len(t.raw) != before: last = time.time()


def start(api, tmp, home, *args, env=None, plain=False):
    ws = os.path.join(tmp, "ws")
    os.makedirs(ws, exist_ok=True)
    os.makedirs(os.path.join(tmp, home), exist_ok=True)
    t = Terminal(api, ws, os.path.join(tmp, home), args=("--no-undo", *args), plain=plain, env={**api.env, **(env or {})})
    t.keys = lambda *all: [(t.send(k), settle(t, 0.35)) for k in all]
    t.file = lambda name: json.loads(pathlib.Path(tmp, home, ".pikachu", name).read_text())
    if not plain: until(lambda: t.alt and t.images > 0, "the interface", pump=t.pump)
    settle(t, 0.5)
    return t


def stop(t):
    t.send("\x04")
    until(t.exited, "pikachu to exit", pump=t.pump)
    check(os.WIFEXITED(t.status) and os.WEXITSTATUS(t.status) == 0, "it exits cleanly", str(t.status))


def user_texts(body):
    return json.dumps([m for m in body["messages"] if m["role"] == "user"])


def pixel(tmp):
    api = Providers()
    t = start(api, tmp, "home")
    # Nothing is connected, so it asks for that first.
    t.keys("lyber", "\r", "wrong\r")
    until(lambda: ("lyber", False) in api.listed, "the key to be checked", pump=t.pump)
    settle(t, 0.5)
    keys = pathlib.Path(tmp, "home", ".pikachu", "keys.json")
    check(not keys.exists(), "a key the provider refuses isn't saved")
    t.keys(KEYS["lyber"] + "\r")
    until(keys.exists, "the key to be saved", pump=t.pump)
    check(t.file("keys.json") == {"LYBER_API_KEY": KEYS["lyber"]} and stat.S_IMODE(keys.stat().st_mode) == 0o600,
          "a good one is saved, readable only by the user", oct(keys.stat().st_mode))
    settle(t, 0.6)
    t.keys("erg", "\r", "hi there\r")
    until(lambda: api.asked, "the first message", pump=t.pump)
    name, ok, body = api.asked[0]
    check(name == "lyber" and ok and body["model"] == "ergo", "and its chosen model answers", str(api.asked[0])[:300])
    check(KEYS["lyber"].encode() not in t.raw and KEYS["lyber"] not in json.dumps(body), "the key isn't shown or sent as text")
    settle(t, 0.5)

    # A second provider, then a model of it from the one list, in the middle of the conversation.
    api.listed.clear()
    t.keys("/login\r", "groq", "\r", KEYS["groq"] + "\r")
    until(lambda: len(t.file("keys.json")) == 2, "the second key", pump=t.pump)
    settle(t, 0.6)
    t.keys(ESC)
    settle(t, 0.5)
    t.keys("/model\r")
    until(lambda: {n for n, ok in api.listed if ok} == {"lyber", "groq"}, "both lists", pump=t.pump)
    check(True, "every connected provider is asked for its models")
    t.keys("groq small", "\r")
    t.keys("go on\r")
    until(lambda: len(api.asked) == 2, "the message after switching", pump=t.pump)
    name, ok, body = api.asked[1]
    check(name == "groq" and ok and body["model"] == "oss-small", "choosing another provider's model switches to it", str(body)[:300])
    check("hi there" in user_texts(body) and "go on" in user_texts(body), "which carries on the conversation", user_texts(body)[:600])
    settle(t, 0.5)

    # A team: a reviewer from the templates, on the other provider.
    t.keys("/team\r", "\r", "\r")  # add a teammate, reviewer
    settle(t, 0.5)
    t.keys("lyber kimi", "\r")
    team = pathlib.Path(tmp, "home", ".pikachu", "team.json")
    until(lambda: team.exists() and t.file("team.json").get("enabled"), "the team", pump=t.pump)
    role = t.file("team.json")["roles"]["reviewer"]
    check(role["provider"] == "lyber" and role["model"] == "kimi" and role["tools"] == ["read_file", "bash"] and role["description"],
          "a teammate is added with a few keys, and turns the team on", str(role))
    # Something else: name, purpose, may edit, same as the lead.
    settle(t, 0.5)
    t.keys(DOWN, "\r")  # from the new one to "add"
    t.keys("6", "UI Polish\r", "Polishes the interface.\r", "2", "\r")
    until(lambda: "ui-polish" in t.file("team.json")["roles"], "the custom teammate", pump=t.pump)
    role = t.file("team.json")["roles"]["ui-polish"]
    check(role["description"] == "Polishes the interface." and "write_file" in role["tools"] and "provider" not in role,
          "or named and described by the user", str(role))
    t.keys(ESC)
    settle(t, 0.5)
    t.keys("/clear\r", "build it\r")
    until(lambda: len(api.asked) == 3, "the lead's request", pump=t.pump)
    task = [x["function"] for x in api.asked[2][2]["tools"] if x["function"]["name"] == "task"]
    check(task and "reviewer: Reviews" in task[0]["description"] and "lyber/kimi" in task[0]["description"] and "ui-polish" in task[0]["description"],
          "the lead can give them tasks from the next conversation", str(task)[:900])
    settle(t, 0.5)
    # Changing and removing one.
    t.keys("/team\r", "4", "2", "3")  # reviewer, reasoning effort, medium
    until(lambda: t.file("team.json")["roles"]["reviewer"].get("effort") == "medium", "the effort", pump=t.pump)
    settle(t, 0.5)
    t.keys("3")  # may it edit files?
    until(lambda: "write_file" in t.file("team.json")["roles"]["reviewer"]["tools"], "the tools", pump=t.pump)
    check(True, "a teammate can be changed in place")
    settle(t, 0.5)
    t.keys("6")  # remove
    until(lambda: "reviewer" not in t.file("team.json")["roles"], "it to be removed", pump=t.pump)
    check("ui-polish" in t.file("team.json")["roles"], "removing one leaves the others")
    t.keys(ESC)
    settle(t, 0.5)
    stop(t)

    # The next session starts with the last provider, though two are connected.
    t = start(api, tmp, "home")
    t.keys("again\r")
    until(lambda: len(api.asked) == 4, "the next session's request", pump=t.pump)
    check(api.asked[3][0] == "groq" and api.asked[3][2]["model"] == "oss-small", "the next session uses the same provider and model")
    settle(t, 0.5)
    t.keys("/logout\r", "\r")
    until(lambda: len(t.file("keys.json")) == 1, "the key to be forgotten", pump=t.pump)
    check(True, "/logout forgets a key")
    t.keys(ESC)
    stop(t)


def unready_role(tmp):
    """A teammate whose provider isn't connected doesn't stop the session."""
    api = Providers()
    home = pathlib.Path(tmp, "home2", ".pikachu")
    home.mkdir(parents=True)
    (home / "team.json").write_text(json.dumps({"enabled": True, "roles": {
        "far": {"description": "Far.", "provider": "groq"}, "near": {"description": "Near."}}}))
    t = start(api, tmp, "home2", env={"LYBER_API_KEY": KEYS["lyber"]}, plain=not PIXEL)
    t.keys("hi\r")
    until(lambda: api.asked, "the request", pump=t.pump)
    task = next(x["function"]["description"] for x in api.asked[0][2]["tools"] if x["function"]["name"] == "task")
    check("near: Near." in task and "far: Far." not in task, "a teammate that isn't ready is left out, and the rest work", task)
    settle(t, 0.5)
    stop(t)


def plain(tmp):
    api = Providers()
    t = start(api, tmp, "home3", plain=True)
    seen = lambda text: until(lambda: text.encode() in t.raw, text, pump=t.pump)
    seen("Connect a provider")
    t.keys("lyber", "\r")
    seen("Lyber API key")
    t.keys(KEYS["lyber"] + "\n")
    seen("connected Lyber")
    seen("Select one of Lyber's models")
    t.keys("kimi", "\r")
    seen("model set to kimi (Lyber)")
    check(KEYS["lyber"].encode() not in t.raw, "the plain interface doesn't show the key either")
    t.keys("hello\n")
    until(lambda: api.asked, "the message", pump=t.pump)
    check(api.asked[0][2]["model"] == "kimi", "and the model answers")
    seen("hello from lyber")
    settle(t, 0.5)
    t.keys("/team\n")
    seen("Your team")
    t.keys("\r", "2")
    seen("What does researcher run on?")
    t.keys("\r")
    seen("added researcher")
    check("researcher" in t.file("team.json")["roles"], "teammates can be added there too")
    t.keys(ESC)
    settle(t, 0.5)
    t.keys("/exit\n")
    until(t.exited, "pikachu to exit", pump=t.pump)


def web(tmp):
    """An Exa key for web search is checked and kept like a provider's, without switching the model."""
    api, keys = Providers(), []

    class Exa(http.server.BaseHTTPRequestHandler):
        def log_message(self, *a): pass

        def do_POST(self):
            self.rfile.read(int(self.headers["content-length"]))
            keys.append(self.headers.get("x-api-key"))
            ok = keys[-1] == "exa-good"
            text = "Title: Exa" if ok else "web_search_exa error (401): Invalid API key."
            out = json.dumps({"jsonrpc": "2.0", "id": 1, "result": {"isError": not ok, "content": [{"type": "text", "text": text}]}}).encode()
            self.send_response(200)
            self.send_header("content-length", str(len(out)))
            self.end_headers()
            self.wfile.write(out)

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Exa)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    t = start(api, tmp, "home6", plain=True, env={"EXA_MCP_URL": f"http://127.0.0.1:{server.server_port}", "LYBER_API_KEY": KEYS["lyber"]})
    seen = lambda text: until(lambda: text.encode() in t.raw, text, pump=t.pump)
    t.keys("/login exa\n")
    seen("Exa web search API key")
    t.keys("exa-bad\n")
    seen("didn't accept it")
    check(not pathlib.Path(tmp, "home6", ".pikachu", "keys.json").exists(), "a bad Exa key isn't saved")
    t.keys("exa-good\n")
    seen("connected Exa web search")
    check(keys == ["exa-bad", "exa-good"] and t.file("keys.json") == {"EXA_API_KEY": "exa-good"}, "a good one is", str(keys))
    check(b"exa-good" not in t.raw, "without showing it")
    t.keys("/logout exa\n")
    seen("forgot the key for Exa web search")
    check(t.file("keys.json") == {}, "and /logout exa forgets it")
    t.keys("/exit\n")
    until(t.exited, "pikachu to exit", pump=t.pump)


def browser(tmp):
    """Signing in to ChatGPT, whose success provider_test.py covers: stopping it, or declining, leaves the session usable."""
    api = Providers()
    env = {"PIKACHU_TEST_CHATGPT": f"http://127.0.0.1:{api.server.server_port}"}
    t = start(api, tmp, "home4", plain=True, env=env)
    seen = lambda text: until(lambda: text.encode() in t.raw, text, pump=t.pump)
    seen("Connect a provider")
    t.keys("chatgpt", "\r")
    seen("Waiting for you to sign in to ChatGPT")
    t.keys("\x03")
    seen("sign-in cancelled")
    t.raw = b""
    t.keys("chatgpt", "\r")
    seen("Waiting for you to sign in to ChatGPT")
    url = re.search(rb"http://127\.0\.0\.1:\d+/api/accounts/authorize\?\S+", t.raw)[0].decode()
    asked = dict(urllib.parse.parse_qsl(urllib.parse.urlsplit(url).query))
    urllib.request.urlopen(asked["redirect_uri"] + "?" + urllib.parse.urlencode({"error": "access_denied", "state": asked["state"]}), timeout=5)
    seen("it was declined in the browser")
    t.keys("lyber", "\r", KEYS["lyber"] + "\n")
    seen("connected Lyber")
    check(True, "a sign-in that is stopped or declined leaves the session usable")
    t.keys("\r", "/exit\n")
    until(t.exited, "pikachu to exit", pump=t.pump)

    if not PIXEL: return
    t = start(api, tmp, "home5", env=env)  # the pixel interface, with esc
    t.keys("chatgpt", "\r")
    settle(t, 0.5)
    t.keys(ESC)
    settle(t, 0.5)
    t.keys("lyber", "\r", KEYS["lyber"] + "\r")
    settle(t, 0.6)
    t.keys("\r", "hi\r")
    until(lambda: api.asked, "a message", pump=t.pump)
    check(api.asked[0][:2] == ("lyber", True), "in the pixel interface too")
    settle(t, 0.5)
    stop(t)


if __name__ == "__main__":
    tests = {f.__name__: f for f in (pixel, unready_role, plain, web, browser) if PIXEL or f is not pixel}
    named = [a for a in sys.argv[2:] if a and a != "--pixel"]  # cmake may pass an empty one
    if named:
        with tempfile.TemporaryDirectory() as tmp:
            tests[named[0]](tmp)
    else:  # they share nothing, and mostly wait
        runs = [subprocess.Popen([sys.executable, __file__, *sys.argv[1:], name]) for name in tests]
        if any([r.wait() for r in runs]): raise SystemExit("connect tests failed")
        print("all connect tests passed")
