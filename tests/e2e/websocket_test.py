"""End-to-end checks of Responses requests over a WebSocket (OpenAI's WebSocket mode), against a mock server
that speaks both WebSocket and HTTP. argv: ax binary."""
import base64, hashlib, json, os, socketserver, struct, subprocess, sys, tempfile, threading, time

AX = os.path.abspath(sys.argv[1])
GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def check(ok, what, detail=""):
    if not ok:
        raise SystemExit(f"FAIL: {what}\n{detail}")
    print("ok:", what)


def events(step, n):
    """The events of reply n: text, or a list of [tool, input] calls."""
    items = [{"type": "reasoning", "id": f"rs_{n}", "summary": [], "encrypted_content": f"ENC{n}"}]
    if isinstance(step, str):
        items.append({"type": "message", "id": f"msg_{n}", "role": "assistant", "status": "completed",
                      "content": [{"type": "output_text", "text": step, "annotations": []}]})
    else:
        items += [{"type": "function_call", "id": f"fc_{n}_{i}", "call_id": f"call_{n}_{i}", "name": name,
                   "arguments": json.dumps(arg), "status": "completed"} for i, (name, arg) in enumerate(step)]
    out = [{"type": "response.created", "response": {"id": f"resp_{n}"}}]
    for i, item in enumerate(items):
        out.append({"type": "response.output_item.added", "output_index": i, "item": {"type": item["type"]}})
        if item["type"] == "message":
            out.append({"type": "response.output_text.delta", "output_index": i, "delta": step})
        out.append({"type": "response.output_item.done", "output_index": i, "item": item})
    usage = {"input_tokens": 100, "input_tokens_details": {"cached_tokens": 60}, "output_tokens": 5}
    out.append({"type": "response.completed", "response": {"id": f"resp_{n}", "output": items, "usage": usage}})
    return out


class Server:
    """Replies with script[i] (the last one repeats). `websocket` False refuses upgrades with 404, a number refuses
    them with that status, and "silent" never answers them. `lose` is a set
    of reply numbers whose previous_response_id the server claims not to know. `turn_state` sends ChatGPT's
    sticky-routing token, a new one with every reply."""

    def __init__(self, script, websocket=True, lose=(), turn_state=False):
        self.script, self.websocket, self.lose, self.turn_state = script, websocket, set(lose), turn_state
        self.messages, self.posts, self.upgrades, self.replies, self.lock = [], [], 0, 0, threading.Lock()
        server = self

        class Handler(socketserver.StreamRequestHandler):
            def handle(self):
                head = b""
                while not head.endswith(b"\r\n\r\n"):
                    byte = self.rfile.read(1)
                    if not byte:
                        return
                    head += byte
                lines = head.decode().split("\r\n")
                method, path = lines[0].split(" ")[:2]
                headers = {k.lower(): v.strip() for k, _, v in (l.partition(":") for l in lines[1:] if ":" in l)}
                if method == "GET" and headers.get("upgrade", "").lower() == "websocket":
                    with server.lock:
                        server.upgrades += 1
                        server.upgrade_headers = headers
                    if server.websocket == "silent":
                        return time.sleep(20)
                    if isinstance(server.websocket, int) and server.websocket is not True:
                        return self.wfile.write(f"HTTP/1.1 {server.websocket} Refused\r\ncontent-length: 2\r\n\r\n{{}}".encode())
                    if not server.websocket or not path.endswith("/responses"):
                        return self.wfile.write(b"HTTP/1.1 404 Not Found\r\ncontent-length: 2\r\n\r\n{}")
                    accept = base64.b64encode(hashlib.sha1((headers["sec-websocket-key"] + GUID).encode()).digest()).decode()
                    self.wfile.write(f"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                     f"Sec-WebSocket-Accept: {accept}\r\n\r\n".encode())
                    return self.websocket_loop()
                body = json.loads(self.rfile.read(int(headers["content-length"])))
                with server.lock:
                    server.posts.append(body)
                    n = server.next_reply()
                sse = "".join(f"data: {json.dumps(e)}\n\n" for e in events(server.step(n), n)) + "data: [DONE]\n\n"
                self.wfile.write(f"HTTP/1.1 200 OK\r\ncontent-type: text/event-stream\r\ncontent-length: {len(sse)}\r\n"
                                 f"connection: close\r\n\r\n{sse}".encode())

            def read_frame(self):
                b0, b1 = self.rfile.read(2)
                n = b1 & 0x7F
                if n == 126:
                    n = struct.unpack(">H", self.rfile.read(2))[0]
                elif n == 127:
                    n = struct.unpack(">Q", self.rfile.read(8))[0]
                mask = self.rfile.read(4) if b1 & 0x80 else b"\0\0\0\0"
                data = bytes(c ^ mask[i % 4] for i, c in enumerate(self.rfile.read(n)))
                return b0 & 0x0F, data

            def send(self, obj):
                data = json.dumps(obj).encode()
                head = bytes([0x81]) + (bytes([len(data)]) if len(data) < 126 else
                                        bytes([126]) + struct.pack(">H", len(data)) if len(data) < 65536 else
                                        bytes([127]) + struct.pack(">Q", len(data)))
                self.wfile.write(head + data)

            def websocket_loop(self):
                while True:
                    try:
                        opcode, data = self.read_frame()
                    except ValueError:
                        return
                    if opcode == 0x8:
                        return
                    msg = json.loads(data)
                    with server.lock:
                        server.messages.append(msg)
                        lost = msg.get("previous_response_id") and server.replies + 1 in server.lose
                        if lost:
                            server.lose.discard(server.replies + 1)
                        else:
                            n = server.next_reply()
                    if lost:
                        self.send({"type": "error", "status": 400, "error": {
                            "type": "invalid_request_error", "code": "previous_response_not_found", "message": "gone",
                            "param": "previous_response_id"}})
                        continue
                    if server.turn_state:
                        self.send({"type": "codex.response.metadata", "headers": {"X-Codex-Turn-State": f"TS{n}"}})
                    for e in events(server.step(n), n):
                        self.send(e)

        socketserver.ThreadingTCPServer.allow_reuse_address = True
        self.tcp = socketserver.ThreadingTCPServer(("127.0.0.1", 0), Handler)
        self.tcp.daemon_threads = True
        threading.Thread(target=self.tcp.serve_forever, daemon=True).start()
        self.url = f"http://127.0.0.1:{self.tcp.server_address[1]}"

    def next_reply(self):
        self.replies += 1
        return self.replies

    def step(self, n):
        return self.script[min(n, len(self.script)) - 1]


def run(server, provider_env=None, switch="on", args=()):
    """`switch` is PIKACHU_WEBSOCKET (None leaves it unset); `args` go before the prompt."""
    home = tempfile.mkdtemp(dir=work)
    env = {"PATH": os.environ["PATH"], "HOME": home, "OPENAI_API_KEY": "KEY", "OPENAI_BASE_URL": server.url + "/v1",
           **({"PIKACHU_WEBSOCKET": switch} if switch is not None else {}), **(provider_env or {})}
    p = subprocess.run([AX, *(["-p", "openai"] if not provider_env else []), *args, "hi"], cwd=ws, env=env,
                       capture_output=True, text=True, timeout=60)
    usage = []
    if os.path.exists(f"{home}/.pikachu/usage.jsonl"):
        with open(f"{home}/.pikachu/usage.jsonl") as f:
            usage = [json.loads(l) for l in f]
    return p.returncode, p.stdout + p.stderr, usage


def test_continues():
    with open(f"{ws}/a.txt", "w") as f:
        f.write("file contents\n")
    s = Server([[["read_file", {"path": "a.txt"}]], [["read_file", {"path": "a.txt"}]], "all done"])
    code, out, usage = run(s)
    check(code == 0 and "all done" in out, "a turn works over the WebSocket", out)
    check(s.upgrades == 1 and not s.posts and len(s.messages) == 3, "one connection, no HTTP requests",
          f"{s.upgrades} upgrades, {len(s.posts)} posts, {len(s.messages)} messages")
    first, second, third = s.messages
    check(all(m["type"] == "response.create" for m in s.messages) and "previous_response_id" not in first and
          first["model"] and first["tools"] and first["input"], "the first request sends everything", str(first)[:300])
    check(second["previous_response_id"] == "resp_1" and [i["type"] for i in second["input"]] == ["function_call_output"]
          and second["input"][0]["call_id"] == "call_1_0" and "file contents" in second["input"][0]["output"],
          "later ones send only what is new", str(second["input"]))
    check(third["previous_response_id"] == "resp_2" and len(third["input"]) == 1, "and keep continuing", str(third["input"]))
    check(all(second[k] == first[k] for k in ("model", "tools", "store", "reasoning")), "with the same settings")
    check([u.get("transport") for u in usage] == ["websocket", "websocket-incremental", "websocket-incremental"],
          "the usage log says how each request went", str([u.get("transport") for u in usage]))
    check(s.upgrade_headers.get("authorization") == "Bearer KEY" and "content-type" not in s.upgrade_headers,
          "the upgrade is signed in", str(s.upgrade_headers))


def test_lost_state():
    s = Server([[["read_file", {"path": "a.txt"}]], "done"], lose={2})
    code, out, usage = run(s)
    check(code == 0 and "done" in out and len(s.messages) == 3, "a reply the server lost is asked again", out)
    check("previous_response_id" in s.messages[1] and "previous_response_id" not in s.messages[2] and
          len(s.messages[2]["input"]) > len(s.messages[1]["input"]), "with the whole input", str(s.messages[2])[:300])
    check("previous_response_not_found" not in out, "without bothering the user", out)


def test_turn_state():
    s = Server([[["read_file", {"path": "a.txt"}]], [["read_file", {"path": "a.txt"}]], "all done"], turn_state=True)
    code, out, usage = run(s)
    check(code == 0 and "all done" in out and len(s.messages) == 3, "a turn with a routing token works", out)
    check("client_metadata" not in s.messages[0], "the first request has no token yet", str(s.messages[0]))
    check(all(m.get("client_metadata") == {"x-codex-turn-state": "TS1"} for m in s.messages[1:]),
          "the rest of the turn sends back the first token", str([m.get("client_metadata") for m in s.messages]))


def test_fallback():
    s = Server([[["read_file", {"path": "a.txt"}]], "done"], websocket=False)
    code, out, usage = run(s)
    check(code == 0 and "done" in out and len(s.posts) == 2, "a server without WebSocket mode gets HTTP", out)
    check(s.upgrades == 1, "and is only asked once", f"{s.upgrades} upgrades")
    check([u.get("transport") for u in usage] == ["http", "http"], "the usage log says so", str(usage))


def test_temporary_refusal():
    s = Server([[["read_file", {"path": "a.txt"}]], "done"], websocket=503)
    code, out, usage = run(s)
    check(code == 0 and "done" in out and len(s.posts) == 2, "a temporary refusal sends that request over HTTP", out)
    check(s.upgrades == 2, "and the next request tries the WebSocket again", f"{s.upgrades} upgrades")


def test_silent_server():
    s = Server([[["read_file", {"path": "a.txt"}]], "done"], websocket="silent")
    started = time.monotonic()
    code, out, usage = run(s)
    took = time.monotonic() - started
    check(code == 0 and "done" in out and len(s.posts) == 2, "a server that never answers the upgrade gets HTTP", out)
    check(took < 19, "after at most 15 seconds", f"{took:.1f} s")
    check(s.upgrades == 1, "and isn't asked again for a while", f"{s.upgrades} upgrades")


def test_switch():
    # Off unless asked for: HTTP by default, PIKACHU_WEBSOCKET=on or --websocket turns it on, the flag wins.
    for switch, args, want, what in ((None, (), 0, "HTTP by default"), ("off", (), 0, "PIKACHU_WEBSOCKET=off"),
                                     (None, ("--websocket",), 1, "--websocket"),
                                     ("on", ("--no-websocket",), 0, "--no-websocket wins over the variable")):
        s = Server(["done"])
        code, out, usage = run(s, switch=switch, args=args)
        check(code == 0 and s.upgrades == want and len(s.posts) == 1 - want, what, out)
        check([u.get("transport") for u in usage] == ["websocket" if want else "http"], what + ": transport logged", usage)
    code, out, _ = run(Server(["done"]), switch="yes")
    check(code == 2 and "PIKACHU_WEBSOCKET must be on or off" in out, "another value is an error", out)


def test_other_providers():
    # Off unless the provider says it takes WebSocket requests: xAI's Responses API doesn't here.
    s = Server(["done"])
    code, out, _ = run(s, {"XAI_API_KEY": "KEY", "XAI_BASE_URL": s.url + "/v1", "PIKACHU_PROVIDER": "xai"})
    check(code == 0 and s.upgrades == 0 and len(s.posts) == 1, "providers without it use HTTP", out)
    # A configured provider can offer it, which the switch then turns on.
    path = f"{tempfile.mkdtemp(dir=work)}/models.json"
    s2 = Server(["done"])
    with open(path, "w") as f:
        json.dump({"providers": {"local": {"name": "Local", "api": "openai-responses", "baseUrl": s2.url + "/v1",
                                           "requiresKey": False, "websocket": True, "models": [{"id": "m"}]}}}, f)
    code, out, _ = run(s2, {"PIKACHU_MODELS_FILE": path, "PIKACHU_PROVIDER": "local"})
    check(code == 0 and s2.upgrades == 1 and len(s2.messages) == 1, "a configured provider can use it", out)
    with open(path, "w") as f:
        json.dump({"providers": {"local": {"name": "Local", "api": "openai-completions", "baseUrl": s2.url + "/v1",
                                           "requiresKey": False, "websocket": True, "models": [{"id": "m"}]}}}, f)
    code, out, _ = run(s2, {"PIKACHU_MODELS_FILE": path, "PIKACHU_PROVIDER": "local"})
    check(code != 0 and "websocket is only supported for openai-responses" in out, "but only with the Responses API", out)


with tempfile.TemporaryDirectory() as work:
    work = os.path.realpath(work)
    ws = os.path.join(work, "ws")
    os.makedirs(ws)
    for test in (test_continues, test_lost_state, test_turn_state, test_fallback, test_temporary_refusal,
                 test_silent_server, test_switch, test_other_providers):
        test()
print("all websocket tests passed")
