"""Connecting providers and choosing among all their models, from inside a session, in both interfaces.
Two providers are mocked: Lyber and Groq. argv: pikachu binary."""
import base64, http.server, json, os, pathlib, re, stat, subprocess, sys, tempfile, threading, urllib.parse, urllib.request

from pixel_test import Terminal, check, until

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


def start(api, tmp, home, *args, env=None, plain=False):
    ws = os.path.join(tmp, "ws")
    os.makedirs(ws, exist_ok=True)
    os.makedirs(os.path.join(tmp, home), exist_ok=True)
    t = Terminal(api, ws, os.path.join(tmp, home), args=("--no-undo", *args), plain=plain, env={**api.env, **(env or {})})
    t.keys = lambda *all: [(t.send(k), t.pump(0.35)) for k in all]
    t.file = lambda name: json.loads(pathlib.Path(tmp, home, ".pikachu", name).read_text())
    if not plain: until(lambda: t.alt and t.images > 0, "the interface", pump=t.pump)
    t.pump(0.5)
    return t


def stop(t):
    t.send("\x04")
    until(t.exited, "pikachu to exit", pump=t.pump)
    check(os.WIFEXITED(t.status) and os.WEXITSTATUS(t.status) == 0, "it exits cleanly", str(t.status))


def told(t):
    """Whether Rex was told that a key is asked for."""
    asks = re.findall(rb"\x1b\]7501;state=blocked:kind=auth:app=pikachu:msg=([^\x1b]*)", t.raw)
    return asks and all(base64.b64decode(a) == b"Lyber API key" for a in asks) and base64.b64encode(KEYS["lyber"].encode()) not in t.raw


def user_texts(body):
    return json.dumps([m for m in body["messages"] if m["role"] == "user"])


def pixel(tmp):
    api = Providers()
    t = start(api, tmp, "home", env={"REX_BLOCK": "b"})
    # Nothing is connected, so it asks for that first.
    t.keys("lyber", "\r", "wrong\r")
    until(lambda: ("lyber", False) in api.listed, "the key to be checked", pump=t.pump)
    t.pump(0.4)
    keys = pathlib.Path(tmp, "home", ".pikachu", "keys.json")
    check(not keys.exists(), "a key the provider refuses isn't saved")
    t.keys(KEYS["lyber"] + "\r")
    until(keys.exists, "the key to be saved", pump=t.pump)
    check(t.file("keys.json") == {"LYBER_API_KEY": KEYS["lyber"]} and stat.S_IMODE(keys.stat().st_mode) == 0o600,
          "a good one is saved, readable only by the user", oct(keys.stat().st_mode))
    t.pump(0.6)
    t.keys("erg", "\r", "hi there\r")
    until(lambda: api.asked, "the first message", pump=t.pump)
    name, ok, body = api.asked[0]
    check(name == "lyber" and ok and body["model"] == "ergo", "and its chosen model answers", str(api.asked[0])[:300])
    check(KEYS["lyber"].encode() not in t.raw and KEYS["lyber"] not in json.dumps(body), "the key isn't shown or sent as text")
    check(told(t), "Rex is told that a key is asked for, and not the key")
    t.pump(0.5)

    # A second provider, then a model of it from the one list, in the middle of the conversation.
    api.listed.clear()
    t.keys("/login\r", "groq", "\r", KEYS["groq"] + "\r")
    until(lambda: len(t.file("keys.json")) == 2, "the second key", pump=t.pump)
    t.pump(0.6)
    t.keys(ESC)
    t.pump(0.3)
    t.keys("/model\r")
    until(lambda: {n for n, ok in api.listed if ok} == {"lyber", "groq"}, "both lists", pump=t.pump)
    check(True, "every connected provider is asked for its models")
    t.keys("groq small", "\r")
    t.keys("go on\r")
    until(lambda: len(api.asked) == 2, "the message after switching", pump=t.pump)
    name, ok, body = api.asked[1]
    check(name == "groq" and ok and body["model"] == "oss-small", "choosing another provider's model switches to it", str(body)[:300])
    check("hi there" in user_texts(body) and "go on" in user_texts(body), "which carries on the conversation", user_texts(body)[:600])
    t.pump(0.5)

    stop(t)

    # The next session starts with the last provider, though two are connected.
    t = start(api, tmp, "home")
    t.keys("again\r")
    until(lambda: len(api.asked) == 3, "the next session's request", pump=t.pump)
    check(api.asked[2][0] == "groq" and api.asked[2][2]["model"] == "oss-small", "the next session uses the same provider and model")
    t.pump(0.4)
    t.keys("/logout\r", "\r")
    until(lambda: len(t.file("keys.json")) == 1, "the key to be forgotten", pump=t.pump)
    check(True, "/logout forgets a key")
    t.keys(ESC)
    stop(t)


def plain(tmp):
    api = Providers()
    t = start(api, tmp, "home3", plain=True, env={"REX_BLOCK": "b"})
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
    check(told(t), "and tells Rex too")
    t.keys("hello\n")
    until(lambda: api.asked, "the message", pump=t.pump)
    check(api.asked[0][2]["model"] == "kimi", "and the model answers")
    seen("hello from lyber")
    t.pump(0.3)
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

    t = start(api, tmp, "home5", env=env)  # the pixel interface, with esc
    t.keys("chatgpt", "\r")
    t.pump(0.5)
    t.keys(ESC)
    t.pump(0.5)
    t.keys("lyber", "\r", KEYS["lyber"] + "\r")
    t.pump(0.6)
    t.keys("\r", "hi\r")
    until(lambda: api.asked, "a message", pump=t.pump)
    check(api.asked[0][:2] == ("lyber", True), "in the pixel interface too")
    t.pump(0.3)
    stop(t)


if __name__ == "__main__":
    tests = {f.__name__: f for f in (pixel, plain, browser)}
    if len(sys.argv) > 2:  # one of them, by name
        with tempfile.TemporaryDirectory() as tmp:
            tests[sys.argv[2]](tmp)
    else:  # they share nothing, and mostly wait
        runs = [subprocess.Popen([sys.executable, __file__, sys.argv[1], name]) for name in tests]
        if any([r.wait() for r in runs]): raise SystemExit("connect tests failed")
        print("all connect tests passed")
