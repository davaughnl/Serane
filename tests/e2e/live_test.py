"""What the text interface shows while a turn runs, in a real terminal: a command's output as it comes, the file being
written, markdown, and what the turn took. argv: pikachu binary."""
import fcntl, http.server, json, os, pty, re, select, struct, subprocess, sys, tempfile, termios, threading, time

PIKACHU = os.path.abspath(sys.argv[1])


def check(ok, what, detail=""):
    if not ok:
        raise SystemExit(f"FAIL: {what}\n{detail}")
    print("ok:", what)


class Handler(http.server.BaseHTTPRequestHandler):
    """Runs a command, then writes a file slowly, then replies."""
    n = 0

    def log_message(self, *a): pass

    def event(self, kind, **data):
        self.wfile.write(f"event: {kind}\ndata: {json.dumps({'type': kind, **data})}\n\n".encode())
        self.wfile.flush()

    def do_POST(self):
        self.rfile.read(int(self.headers["content-length"]))
        Handler.n += 1
        self.send_response(200)
        self.end_headers()
        self.event("message_start", message={"usage": {"input_tokens": 1000}})
        if Handler.n == 1:
            parts = [json.dumps({"command": "echo part-one; sleep 1.2; echo part-two; touch made.txt"})]
        elif Handler.n == 2:
            body = json.dumps({"path": "poem.txt", "content": "a line\n" * 300})
            parts = [body[i:i + 400] for i in range(0, len(body), 400)]
        else:
            parts = None
        if parts:
            name = "bash" if Handler.n == 1 else "write_file"
            self.event("content_block_start", index=0, content_block={"type": "tool_use", "id": f"t{Handler.n}", "name": name, "input": {}})
            for p in parts:
                self.event("content_block_delta", index=0, delta={"type": "input_json_delta", "partial_json": p})
                if len(parts) > 1: time.sleep(0.15)
        else:
            self.event("content_block_start", index=0, content_block={"type": "text", "text": ""})
            for p in ("It is **do", "ne** with `co", "de`\n\n- item\n"):
                self.event("content_block_delta", index=0, delta={"type": "text_delta", "text": p})
        self.event("content_block_stop", index=0)
        self.event("message_delta", delta={"stop_reason": "tool_use" if parts else "end_turn"}, usage={"output_tokens": 100})
        self.event("message_stop")


with tempfile.TemporaryDirectory() as work:
    work = os.path.realpath(work)
    ws, home = os.path.join(work, "ws"), os.path.join(work, "home")
    os.makedirs(ws), os.makedirs(home)
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    env = {"PATH": "/usr/bin:/bin", "HOME": home, "TERM": "xterm-256color", "ANTHROPIC_API_KEY": "test", "PIKACHU_UI": "plain",
           "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{server.server_port}"}
    pid, fd = pty.fork()
    if pid == 0:
        os.chdir(ws)
        time.sleep(0.1)  # until the size is set
        os.execve(PIKACHU, [PIKACHU, "--no-mcp", "-y"], env)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
    out, seen = b"", {}

    def pump(until, what, seconds=15):
        global out
        end = time.time() + seconds
        while until not in out:
            check(time.time() < end, f"timed out waiting for {what}", out.decode(errors="replace")) if time.time() >= end else None
            if select.select([fd], [], [], 0.05)[0]:
                out += os.read(fd, 65536)
        return time.time()

    pump("›".encode(), "the prompt")
    out = b""
    os.write(fd, b"go\r")
    one = pump(b"\x1b[2mpart-one \xc2\xb7", "the first line of output in the message box")
    two = pump("⎿ part-one".encode(), "the finished command")
    check(two - one > 0.7, "a command's output shows while it runs", str(two - one))
    pump(b"writing poem.txt", "the file being written")
    pump(b"item", "the reply")
    pump(b"changed", "the end")
    text = out.decode(errors="replace")
    for style in ("\x1b[1m", "\x1b[36m"): text = text.replace("\x1b[0m" + style, "")  # a run of one style may come in parts
    lines = [int(n) for n in re.findall(r"writing poem\.txt · (\d+) lines", text)]
    check(len(set(lines)) > 2 and lines == sorted(lines), "the lines of a file being written are counted", str(lines))
    check("\x1b[1mdone\x1b[0m" in text and "\x1b[36mcode\x1b[0m" in text and "• item" in text and "**" not in text, "markdown is drawn", text[-1500:])
    check(re.search(r"\d+\.\ds · 3 requests · in 3\.0k .* · out 300 · \$0\.\d+", text), "the turn's time, tokens and cost are shown", text[-800:])
    check("2 files changed" in text, "changes saved in the background are counted", text[-800:])
    pump(b"\x1b[1m" + "›".encode(), "the next prompt")
    os.write(fd, b"\x04")
    end = time.time() + 20
    while time.time() < end:  # it can't leave until what it printed has been read
        try:
            if select.select([fd], [], [], 0.05)[0] and not os.read(fd, 65536): break
        except OSError:
            break
    else:
        os.kill(pid, 9)
        check(False, "it quits")
    os.waitpid(pid, 0)

    undone = subprocess.run([PIKACHU, "undo"], cwd=ws, env=env, capture_output=True, text=True)
    check(undone.returncode == 0 and not os.listdir(ws), "and undone", undone.stdout + undone.stderr + str(os.listdir(ws)))

    plain = subprocess.run([PIKACHU, "--no-mcp", "hi"], cwd=ws, env=env, capture_output=True, text=True)
    check("It is **done** with `code`" in plain.stdout, "output that isn't to a terminal keeps its markdown", plain.stdout)
print("all live tests passed")
