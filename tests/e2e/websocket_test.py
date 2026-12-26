"""End-to-end checks of Responses requests over a WebSocket (OpenAI's WebSocket mode), against a mock server
that speaks both WebSocket and HTTP. argv: ax binary."""
import base64, hashlib, json, os, socketserver, struct, subprocess, sys, tempfile, threading, time

from terminal_test import check

AX = os.path.abspath(sys.argv[1])
GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
READ = [["read_file", {"path": "a.txt"}]]
CLOSE = 0x8  # opcode of a closing frame


def output_items(step, n):
    """What reply n holds: reasoning, then text or a list of [tool, input] calls."""
    reasoning = {"type": "reasoning", "id": f"rs_{n}", "summary": [], "encrypted_content": f"ENC{n}"}
    if isinstance(step, str):
        part = {"type": "output_text", "text": step, "annotations": []}
        return [reasoning, {"type": "message", "id": f"msg_{n}", "role": "assistant", "status": "completed", "content": [part]}]
    return [reasoning] + [{"type": "function_call", "id": f"fc_{n}_{i}", "call_id": f"call_{n}_{i}", "name": name,
                           "arguments": json.dumps(arg), "status": "completed"} for i, (name, arg) in enumerate(step)]


def events(step, n):
    items = output_items(step, n)

    def item_events(i, item):
        yield {"type": "response.output_item.added", "output_index": i, "item": {"type": item["type"]}}
        if item["type"] == "message":
            yield {"type": "response.output_text.delta", "output_index": i, "delta": step}
        yield {"type": "response.output_item.done", "output_index": i, "item": item}

    usage = {"input_tokens": 100, "input_tokens_details": {"cached_tokens": 60}, "output_tokens": 5}
    return [{"type": "response.created", "response": {"id": f"resp_{n}"}},
            *(event for i, item in enumerate(items) for event in item_events(i, item)),
            {"type": "response.completed", "response": {"id": f"resp_{n}", "output": items, "usage": usage}}]


def http_response(status, body=b"{}", *headers):
    head = "".join(f"{h}\r\n" for h in (f"HTTP/1.1 {status}", *headers, f"content-length: {len(body)}"))
    return head.encode() + b"\r\n" + body


def text_frame(obj):
    data = json.dumps(obj).encode()
    n = len(data)
    length = bytes([n]) if n < 126 else bytes([126]) + struct.pack(">H", n) if n < 65536 else bytes([127]) + struct.pack(">Q", n)
    return b"\x81" + length + data


def read_frame(stream):
    """One frame from the client: its opcode and unmasked payload. ValueError when the stream has ended."""
    b0, b1 = stream.read(2)
    n = b1 & 0x7F
    if n in (126, 127):
        size, form = (2, ">H") if n == 126 else (8, ">Q")
        n = struct.unpack(form, stream.read(size))[0]
    mask = stream.read(4) if b1 & 0x80 else bytes(4)
    return b0 & 0x0F, bytes(c ^ mask[i % 4] for i, c in enumerate(stream.read(n)))


def read_request(stream):
    """The request line's method and path, and the headers, or None if the client went away first."""
    head = b""
    while not head.endswith(b"\r\n\r\n"):
        byte = stream.read(1)
        if not byte:
            return None
        head += byte
    first, *rest = head.decode().split("\r\n")
    headers = {name.lower(): value.strip() for name, colon, value in (line.partition(":") for line in rest) if colon}
    return (*first.split(" ")[:2], headers)


class Handler(socketserver.StreamRequestHandler):
    def handle(self):
        request = read_request(self.rfile)
        if not request:
            return
        method, path, headers = request
        if method == "GET" and headers.get("upgrade", "").lower() == "websocket":
            self.upgrade(path, headers)
        else:
            self.post(json.loads(self.rfile.read(int(headers["content-length"]))))

    def post(self, body):
        mock = self.server.mock
        with mock.lock:
            mock.posts.append(body)
            n = mock.next_reply()
        sse = "".join(f"data: {json.dumps(e)}\n\n" for e in mock.reply(n)) + "data: [DONE]\n\n"
        self.wfile.write(http_response("200 OK", sse.encode(), "content-type: text/event-stream", "connection: close"))

    def upgrade(self, path, headers):
        mock = self.server.mock
        with mock.lock:
            mock.upgrades += 1
            mock.upgrade_headers = headers
        if mock.websocket == "silent":
            return time.sleep(20)
        if type(mock.websocket) is int:
            return self.wfile.write(http_response(f"{mock.websocket} Refused"))
        if not mock.websocket or not path.endswith("/responses"):
            return self.wfile.write(http_response("404 Not Found"))
        accept = base64.b64encode(hashlib.sha1((headers["sec-websocket-key"] + GUID).encode()).digest()).decode()
        self.wfile.write(f"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         f"Sec-WebSocket-Accept: {accept}\r\n\r\n".encode())
        while True:
            try:
                opcode, data = read_frame(self.rfile)
            except ValueError:
                return
            if opcode == CLOSE:
                return
            self.answer(json.loads(data))

    def answer(self, message):
        mock = self.server.mock
        with mock.lock:
            mock.messages.append(message)
            number = mock.replies + 1
            lost = message.get("previous_response_id") and number in mock.lose
            if lost:
                mock.lose.discard(number)
            else:
                mock.next_reply()
        if lost:
            error = {"type": "invalid_request_error", "code": "previous_response_not_found", "message": "gone",
                     "param": "previous_response_id"}
            out = [{"type": "error", "status": 400, "error": error}]
        else:
            token = {"type": "codex.response.metadata", "headers": {"X-Codex-Turn-State": f"TS{number}"}}
            out = [*([token] if mock.turn_state else []), *mock.reply(number)]
        for event in out:
            self.wfile.write(text_frame(event))


class Server:
    """Replies with script[i] (the last one repeats). `websocket` False refuses upgrades with 404, a number refuses
    them with that status, and "silent" never answers them. `lose` is a set
    of reply numbers whose previous_response_id the server claims not to know. `turn_state` sends ChatGPT's
    sticky-routing token, a new one with every reply."""

    def __init__(self, script, websocket=True, lose=(), turn_state=False):
        self.script, self.websocket, self.lose, self.turn_state = script, websocket, set(lose), turn_state
        self.messages, self.posts, self.upgrades, self.replies, self.lock = [], [], 0, 0, threading.Lock()
        socketserver.ThreadingTCPServer.allow_reuse_address = True
        tcp = socketserver.ThreadingTCPServer(("127.0.0.1", 0), Handler)
        tcp.daemon_threads, tcp.mock = True, self
        threading.Thread(target=tcp.serve_forever, daemon=True).start()
        self.url = f"http://127.0.0.1:{tcp.server_address[1]}"

    def next_reply(self):
        self.replies += 1
        return self.replies

    def reply(self, n):
        return events(self.script[min(n, len(self.script)) - 1], n)


def run(server, provider_env=None, switch="on", args=()):
    """`switch` is SERANE_WEBSOCKET (None leaves it unset); `args` go before the prompt."""
    home = tempfile.mkdtemp(dir=work)
    env = {"PATH": os.environ["PATH"], "HOME": home, "OPENAI_API_KEY": "KEY", "OPENAI_BASE_URL": server.url + "/v1",
           **({} if switch is None else {"SERANE_WEBSOCKET": switch}), **(provider_env or {})}
    command = [AX, *([] if provider_env else ["-s", "openai"]), *args, "hi"]
    p = subprocess.run(command, cwd=ws, env=env, capture_output=True, text=True, timeout=60)
    log, usage = f"{home}/.serane/usage.jsonl", []
    if os.path.exists(log):
        with open(log) as f:
            usage = [json.loads(line) for line in f]
    return p.returncode, p.stdout + p.stderr, usage


def transports(usage):
    return [u.get("transport") for u in usage]


def two_step(**behaviour):
    """A turn with one tool call, against a server that behaves as given."""
    server = Server([READ, "done"], **behaviour)
    code, out, usage = run(server)
    return server, code == 0 and "done" in out, out, usage


def test_continues():
    with open(f"{ws}/a.txt", "w") as f:
        f.write("file contents\n")
    s = Server([READ, READ, "all done"])
    code, out, usage = run(s)
    check(code == 0 and "all done" in out, "a turn works over the WebSocket", out)
    check(s.upgrades == 1 and not s.posts and len(s.messages) == 3, "one connection, no HTTP requests",
          f"{s.upgrades} upgrades, {len(s.posts)} posts, {len(s.messages)} messages")
    first, second, third = s.messages
    complete = all(first[k] for k in ("model", "tools", "input")) and "previous_response_id" not in first
    check(complete and {m["type"] for m in s.messages} == {"response.create"}, "the first request sends everything", str(first)[:300])
    sent = second["input"]
    check(second["previous_response_id"] == "resp_1" and [i["type"] for i in sent] == ["function_call_output"]
          and sent[0]["call_id"] == "call_1_0" and "file contents" in sent[0]["output"], "later ones send only what is new", str(sent))
    check(third["previous_response_id"] == "resp_2" and len(third["input"]) == 1, "and keep continuing", str(third["input"]))
    check(all(second[k] == first[k] for k in ("model", "tools", "store", "reasoning")), "with the same settings")
    check(transports(usage) == ["websocket", "websocket-incremental", "websocket-incremental"],
          "the usage log says how each request went", str(transports(usage)))
    signed = s.upgrade_headers
    check(signed.get("authorization") == "Bearer KEY" and "content-type" not in signed, "the upgrade is signed in", str(signed))


def test_lost_state():
    s, worked, out, _ = two_step(lose={2})
    check(worked and len(s.messages) == 3, "a reply the server lost is asked again", out)
    _, lost, again = s.messages
    check("previous_response_id" in lost and "previous_response_id" not in again and len(again["input"]) > len(lost["input"]),
          "with the whole input", str(again)[:300])
    check("previous_response_not_found" not in out, "without bothering the user", out)


def test_turn_state():
    s = Server([READ, READ, "all done"], turn_state=True)
    code, out, _ = run(s)
    check(code == 0 and "all done" in out and len(s.messages) == 3, "a turn with a routing token works", out)
    first, *later = s.messages
    check("client_metadata" not in first, "the first request has no token yet", str(first))
    check(all(m.get("client_metadata") == {"x-codex-turn-state": "TS1"} for m in later),
          "the rest of the turn sends back the first token", str([m.get("client_metadata") for m in s.messages]))


def test_fallback():
    s, worked, out, usage = two_step(websocket=False)
    check(worked and len(s.posts) == 2, "a server without WebSocket mode gets HTTP", out)
    check(s.upgrades == 1, "and is only asked once", f"{s.upgrades} upgrades")
    check(transports(usage) == ["http", "http"], "the usage log says so", str(usage))


def test_temporary_refusal():
    s, worked, out, _ = two_step(websocket=503)
    check(worked and len(s.posts) == 2, "a temporary refusal sends that request over HTTP", out)
    check(s.upgrades == 2, "and the next request tries the WebSocket again", f"{s.upgrades} upgrades")


def test_silent_server():
    started = time.monotonic()
    s, worked, out, _ = two_step(websocket="silent")
    took = time.monotonic() - started
    check(worked and len(s.posts) == 2, "a server that never answers the upgrade gets HTTP", out)
    check(took < 19, "after at most 15 seconds", f"{took:.1f} s")
    check(s.upgrades == 1, "and isn't asked again for a while", f"{s.upgrades} upgrades")


def test_switch():
    # Off unless asked for: HTTP by default, SERANE_WEBSOCKET=on or --websocket turns it on, the flag wins.
    cases = (("HTTP by default", None, (), False), ("SERANE_WEBSOCKET=off", "off", (), False),
             ("--websocket", None, ("--websocket",), True), ("--no-websocket wins over the variable", "on", ("--no-websocket",), False))
    for what, switch, args, used in cases:
        s = Server(["done"])
        code, out, usage = run(s, switch=switch, args=args)
        check(code == 0 and s.upgrades == int(used) and len(s.posts) == int(not used), what, out)
        check(transports(usage) == ["websocket" if used else "http"], what + ": transport logged", usage)
    code, out, _ = run(Server(["done"]), switch="yes")
    check(code == 2 and "SERANE_WEBSOCKET must be on or off" in out, "another value is an error", out)


def configured(server, api):
    """Runs against a provider from a models.json that claims WebSocket support for `api`."""
    path = f"{tempfile.mkdtemp(dir=work)}/models.json"
    local = {"name": "Local", "api": api, "baseUrl": server.url + "/v1", "requiresKey": False, "websocket": True,
             "models": [{"id": "m"}]}
    with open(path, "w") as f:
        json.dump({"providers": {"local": local}}, f)
    return run(server, {"SERANE_MODELS_FILE": path, "SERANE_PROVIDER": "local"})


def test_other_providers():
    # Off unless the provider says it takes WebSocket requests: xAI's Responses API doesn't here.
    s = Server(["done"])
    code, out, _ = run(s, {"XAI_API_KEY": "KEY", "XAI_BASE_URL": s.url + "/v1", "SERANE_PROVIDER": "xai"})
    check(code == 0 and s.upgrades == 0 and len(s.posts) == 1, "providers without it use HTTP", out)
    # A configured provider can offer it, which the switch then turns on.
    s = Server(["done"])
    code, out, _ = configured(s, "openai-responses")
    check(code == 0 and s.upgrades == 1 and len(s.messages) == 1, "a configured provider can use it", out)
    code, out, _ = configured(s, "openai-completions")
    check(code != 0 and "websocket is only supported for openai-responses" in out, "but only with the Responses API", out)


with tempfile.TemporaryDirectory() as work:
    work = os.path.realpath(work)
    ws = os.path.join(work, "ws")
    os.makedirs(ws)
    for test in (test_continues, test_lost_state, test_turn_state, test_fallback, test_temporary_refusal,
                 test_silent_server, test_switch, test_other_providers):
        test()
print("all websocket tests passed")
