"""The pixel interface with the real agent, in a terminal that understands kitty graphics well enough to start it.
The screen is made of images, so this checks what reaches the model and the files, not what is drawn
(test_ui.cpp draws it). argv: pikachu binary."""
import http.server, json, os, pty, re, select, struct, subprocess, sys, tempfile, termios, fcntl, threading, time

PIKACHU = os.path.abspath(sys.argv[1])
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
                n = len(api.bodies)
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
                self.wfile.write("".join(f"event: {e}\ndata: {json.dumps({'type': e, **d})}\n\n" for e, d in events).encode())

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        threading.Thread(target=self.server.serve_forever, daemon=True).start()


class Terminal:
    """Answers the checks a kitty-graphics terminal answers, and keeps what is sent."""

    def __init__(self, api, ws, home, args=(), plain=False, env=None, mcp=False):
        self.raw, self.alt, self.images = b"", False, 0
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.environ.clear()
            os.environ.update({ "PIKACHU_APPROVALS": "ask","PATH": "/usr/bin:/bin", "HOME": home, "TERM": "xterm-256color", "PIKACHU_UI": "pixel",
                               "NO_MOTION": "1", "ANTHROPIC_API_KEY": "test",
                               "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{api.server.server_port}"})
            if env is not None:
                for k in ("ANTHROPIC_API_KEY", "ANTHROPIC_BASE_URL"): del os.environ[k]
                os.environ.update(env)
            if plain: os.environ["PIKACHU_UI"] = "plain"
            os.chdir(ws)
            time.sleep(0.1)  # until the size is set
            os.execv(PIKACHU, [PIKACHU, *([] if mcp else ["--no-mcp"]), *args])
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
            self.answer(data)

    def answer(self, data):
        for m in re.finditer(rb"\x1b_G([^;]*);", data):
            keys = dict(kv.split(b"=") for kv in m[1].split(b",") if b"=" in kv)
            if keys.get(b"a") == b"q":
                self.send(f"\x1b_Gi={keys[b'i'].decode()};{'OK' if keys.get(b't') == b'd' else 'EBADF:no'}\x1b\\")
            elif keys.get(b"a") in (b"T", b"t", None) and b"s" in keys:
                self.images += 1
        if b"\x1b]11;?" in data:
            self.send("\x1b]11;rgb:0b0b/0b0b/0b0b\x1b\\")
        if b"\x1b[16t" in data:
            self.send(f"\x1b[6;{CH};{CW}t")
        if re.search(rb"\x1b\[c", data):
            self.send("\x1b[?62;4c")
        if b"\x1b[?1049h" in data:
            self.alt = True
        if b"\x1b[?1049l" in data:
            self.alt = False

    def exited(self):
        pid, status = os.waitpid(self.pid, os.WNOHANG)
        if pid:
            self.status = status
        return bool(pid)


def main():
    with tempfile.TemporaryDirectory() as tmp:
        ws, home = os.path.join(tmp, "ws"), os.path.join(tmp, "home")
        os.makedirs(ws), os.makedirs(home)
        api = Api([[["bash", {"command": "touch made_by_pikachu"}]], "Made it."])
        t = Terminal(api, ws, home)
        until(lambda: t.alt and t.images > 0, "the interface", pump=t.pump)
        check(True, "the pixel interface starts")

        t.send("make a file\r")
        until(lambda: len(api.bodies) >= 1, "the first request", pump=t.pump)
        check(api.bodies[0]["messages"][-1]["content"][-1]["text"].endswith("make a file"), "the prompt reaches the model",
              json.dumps(api.bodies[0]["messages"][-1])[:400])
        t.pump(1.0)  # the question only takes keys after a moment
        check(not os.path.exists(os.path.join(ws, "made_by_pikachu")), "the command waits for approval")
        t.send("y\r")
        until(lambda: len(api.bodies) >= 2, "the tool result", pump=t.pump)
        check(os.path.exists(os.path.join(ws, "made_by_pikachu")), "approving it runs it")
        result = api.bodies[1]["messages"][-1]["content"][0]
        check(result.get("type") == "tool_result" and not result.get("is_error"), "the model gets the result", json.dumps(result)[:400])

        t.send("/model\r")
        t.pump(0.8)
        t.send("\x1b[B\r")  # second model
        t.pump(0.4)
        t.send("/effort\r")
        t.pump(0.4)
        t.send("\x1b[A\x1b[A\r")  # high -> medium -> low
        t.pump(0.4)
        t.send("next prompt\r")
        until(lambda: len(api.bodies) >= 3, "the request with changed settings", pump=t.pump)
        check(api.bodies[2]["model"] == "second" and api.bodies[2]["output_config"]["effort"] == "low",
              "model and reasoning commands apply to the next request", str(api.bodies[2])[:400])

        t.pump(0.5)
        t.send("/handoff anthropic take it from here\r")
        until(lambda: len(api.bodies) >= 4, "the request after a handoff", pump=t.pump)
        text = json.dumps(api.bodies[3]["messages"])
        check(len(api.bodies[3]["messages"]) == 1 and "You are taking over" in text and "make a file" in text and
              "take it from here" in text, "/handoff starts a new conversation with an account of this one", text[:900])

        t.pump(0.5)
        t.send("/history\r")  # a command, whose output goes to the screen and not the terminal
        t.pump(0.5)
        t.send("\x1b")  # cancel the conversation picker
        t.pump(0.2)
        t.send("\x04")  # Ctrl-D
        until(t.exited, "pikachu to exit", pump=t.pump)
        t.pump(0.3)
        check(os.WIFEXITED(t.status) and os.WEXITSTATUS(t.status) == 0, "it exits cleanly", str(t.status))
        tail = t.raw[t.raw.rfind(b"\x1b[?1049l"):]
        check(not t.alt and b"pikachu --session" in tail, "afterwards, it says how to continue", repr(tail[-300:]))
        check(len(api.bodies) == 4, "commands don't reach the model")
        env = { "PIKACHU_APPROVALS": "ask","PATH": "/usr/bin:/bin", "HOME": home, "ANTHROPIC_API_KEY": "test",
               "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{api.server.server_port}"}
        p = subprocess.run([PIKACHU, "--no-mcp", "-c", "follow up"], cwd=ws, env=env,
                           capture_output=True, text=True, timeout=20)
        check(p.returncode == 0 and api.bodies[-1]["model"] == "second" and
              api.bodies[-1]["output_config"]["effort"] == "low",
              "resuming keeps the selected model and reasoning", p.stdout + p.stderr)

        plain = Terminal(api, ws, home, args=("--no-save",), plain=True)
        until(lambda: b"\xe2\x80\xba" in plain.raw, "plain prompt", pump=plain.pump)
        plain.send("/model\r")
        until(lambda: b"Select model" in plain.raw, "plain model picker", pump=plain.pump)
        # The picker starts on the current model, which the session above already set to "second", so choose
        # by number rather than by moving from wherever the cursor starts.
        plain.send("2")
        until(lambda: b"model set to second" in plain.raw, "plain model selection", pump=plain.pump)
        plain.send("/effort\r")
        until(lambda: b"Reasoning effort" in plain.raw, "plain reasoning picker", pump=plain.pump)
        plain.send("2")  # default, low, ...
        until(lambda: b"effort set to low" in plain.raw, "plain reasoning selection", pump=plain.pump)
        plain.send("plain prompt\r")
        until(lambda: len(api.bodies) >= 6, "plain request", pump=plain.pump)
        check(api.bodies[-1]["model"] == "second" and api.bodies[-1]["output_config"]["effort"] == "low",
              "plain terminal picker selections apply", str(api.bodies[-1])[:400])
        plain.send("/exit\r")
        until(plain.exited, "plain interface exit", pump=plain.pump)

        with open(os.path.join(home, ".pikachu", "models.json"), "w") as f:
            json.dump({"providers": {"local": {"name": "Local server", "api": "anthropic-messages", "requiresKey": False,
                                               "baseUrl": f"http://127.0.0.1:{api.server.server_port}", "models": [{"id": "tiny"}]}}}, f)
        plain = Terminal(api, ws, home, args=("-p", "anthropic"), plain=True)
        until(lambda: b"\xe2\x80\xba" in plain.raw, "plain prompt", pump=plain.pump)
        plain.send("remember this\r")
        until(lambda: len(api.bodies) >= 7 and b"Made it." in plain.raw, "plain reply", pump=plain.pump)
        plain.pump(0.3)
        plain.send("/handoff\r")
        until(lambda: b"Hand off to" in plain.raw, "handoff picker", pump=plain.pump)
        plain.send("1")
        until(lambda: b"Handed off 1 turn" in plain.raw, "the handoff", pump=plain.pump)
        plain.send("go on\r")
        until(lambda: len(api.bodies) >= 8, "the request after a handoff", pump=plain.pump)
        check(api.bodies[7]["model"] == "tiny" and "remember this" in json.dumps(api.bodies[7]["messages"]),
              "the handoff picker's choice takes over", str(api.bodies[7])[:900])
        plain.send("/exit\r")
        until(plain.exited, "plain interface exit", pump=plain.pump)


if __name__ == "__main__":
    main()
