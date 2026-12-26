"""Shared helpers for e2e tests: checks, the mock Messages API and a PTY. argv: serane binary."""
import http.server, json, os, pty, select, struct, sys, termios, fcntl, threading, time

SERANE = os.path.abspath(sys.argv[1])
COLS, ROWS, CW, CH = 100, 30, 10, 20


def check(ok, what, detail=""):
    if not ok:
        raise SystemExit(f"FAIL: {what}\n{detail}")
    print("ok:", what)


def until(cond, what, seconds=15, pump=None):
    end = time.time() + seconds
    while not cond():
        if time.time() > end:
            raise SystemExit(f"FAIL: timed out waiting for {what}")
        if pump:
            pump(0.05)
        else:
            time.sleep(0.02)


def reply(step, n):
    """Reply n of a mock Messages API as an event stream: text, or a list of [tool, input] calls."""
    if isinstance(step, str):
        blocks = [({"type": "text", "text": ""}, {"type": "text_delta", "text": step})]
    else:
        blocks = [({"type": "tool_use", "id": f"t{n}_{i}", "name": name, "input": {}},
                   {"type": "input_json_delta", "partial_json": json.dumps(arg)}) for i, (name, arg) in enumerate(step)]
    events = [("message_start", {"message": {"usage": {"input_tokens": 1}}})]
    for i, (block, delta) in enumerate(blocks):
        events += [("content_block_start", {"index": i, "content_block": block}),
                   ("content_block_delta", {"index": i, "delta": delta}), ("content_block_stop", {"index": i})]
    stop = "end_turn" if isinstance(step, str) else "tool_use"
    events += [("message_delta", {"delta": {"stop_reason": stop}, "usage": {"output_tokens": 1}}), ("message_stop", {})]
    return "".join(f"event: {e}\ndata: {json.dumps({'type': e, **d})}\n\n" for e, d in events).encode()


class Api:
    """Answers request i with script[i]: text, or a list of [tool, input] calls."""

    def __init__(self, script):
        self.bodies = []
        api = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a): pass

            def do_GET(self):
                body = json.dumps({"data": [{"id": "first"}, {"id": "second"}]}).encode()
                self.send_response(200)
                self.send_header("content-length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["content-length"])))
                api.bodies.append(body)
                step = script[min(len(api.bodies), len(script)) - 1]
                self.send_response(200)
                self.end_headers()
                self.wfile.write(reply(step, len(api.bodies)))

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        threading.Thread(target=self.server.serve_forever, daemon=True).start()


class Terminal:
    """Runs serane in a PTY and keeps what it prints."""

    def __init__(self, api, ws, home, args=(), plain=True, env=None, mcp=False, exe=SERANE):
        self.raw = b""
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.environ.clear()
            os.environ.update({"SERANE_APPROVALS": "ask", "PATH": "/usr/bin:/bin", "HOME": home, "TERM": "xterm-256color", "NO_MOTION": "1", "ANTHROPIC_API_KEY": "test",
                               "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{api.server.server_port}"})
            if env is not None:
                for k in ("ANTHROPIC_API_KEY", "ANTHROPIC_BASE_URL"): del os.environ[k]
                os.environ.update(env)
            os.chdir(ws)
            time.sleep(0.1)  # until the size is set
            os.execv(exe, [exe, *([] if mcp else ["--no-mcp"]), *args])
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, COLS * CW, ROWS * CH))
        self.before = termios.tcgetattr(self.fd)

    def send(self, s):
        os.write(self.fd, s.encode())

    def pump(self, seconds):
        end = time.time() + seconds
        while (left := end - time.time()) > 0:
            if not select.select([self.fd], [], [], min(left, 0.05))[0]:
                continue
            try:
                data = os.read(self.fd, 1 << 16)
            except OSError:
                return
            if not data:
                return
            self.raw += data

    def exited(self):
        pid, status = os.waitpid(self.pid, os.WNOHANG)
        if pid:
            self.status = status
        return bool(pid)
