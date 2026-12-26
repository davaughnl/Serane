"""What the text interface shows while a turn runs, in a real terminal: a command's output as it comes, the file being
written, markdown, and what the turn took. argv: serane binary."""
import fcntl, http.server, json, os, pty, re, select, struct, subprocess, sys, tempfile, termios, threading, time

from terminal_test import check
from mock_http import QuietHandler

SERANE = os.path.abspath(sys.argv[1])


POEM = json.dumps({"path": "poem.txt", "content": "a line\n" * 300})
# What the model sends in reply to the first two requests: a tool, its input in pieces, and the pause after each piece.
CALLS = {
    1: ("bash", [json.dumps({"command": "echo part-one; sleep 1.2; echo part-two; touch made.txt"})], 0),
    2: ("write_file", [POEM[i:i + 400] for i in range(0, len(POEM), 400)], 0.15),
}
ANSWER = ("It is **do", "ne** with `co", "de`\n\n- item\n")


class Handler(QuietHandler):
    """Runs a command, then writes a file slowly, then replies."""
    n = 0

    def event(self, kind, **data):
        self.wfile.write(f"event: {kind}\ndata: {json.dumps({'type': kind, **data})}\n\n".encode())
        self.wfile.flush()

    def block(self, content, deltas, pause=0):
        self.event("content_block_start", index=0, content_block=content)
        for delta in deltas:
            self.event("content_block_delta", index=0, delta=delta)
            time.sleep(pause)
        self.event("content_block_stop", index=0)

    def do_POST(self):
        self.rfile.read(int(self.headers["content-length"]))
        Handler.n += 1
        self.send_response(200)
        self.end_headers()
        self.event("message_start", message={"usage": {"input_tokens": 1000}})
        if Handler.n in CALLS:
            name, parts, pause = CALLS[Handler.n]
            self.block({"type": "tool_use", "id": f"t{Handler.n}", "name": name, "input": {}},
                       [{"type": "input_json_delta", "partial_json": p} for p in parts], pause)
        else:
            self.block({"type": "text", "text": ""}, [{"type": "text_delta", "text": p} for p in ANSWER])
        stop = "tool_use" if Handler.n in CALLS else "end_turn"
        self.event("message_delta", delta={"stop_reason": stop}, usage={"output_tokens": 100})
        self.event("message_stop")


class Terminal:
    """serane on a terminal of its own, 100 columns wide."""

    def __init__(self, cwd, env):
        self.out = b""
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.chdir(cwd)
            time.sleep(0.1)  # until the size is set
            os.execve(SERANE, [SERANE, "--no-mcp", "-y"], env)
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))

    def read(self):
        """Takes in what has been printed. False once there is nothing more to come."""
        if not select.select([self.fd], [], [], 0.05)[0]: return True
        try:
            data = os.read(self.fd, 65536)
        except OSError:
            return False
        self.out += data
        return bool(data)

    def pump(self, until, what, seconds=15, after=0):
        """Reads until `until` has been printed past `after`, and returns when that was."""
        end = time.time() + seconds
        while until not in self.out[after:]:
            if time.time() >= end: check(False, f"timed out waiting for {what}", self.out.decode(errors="replace"))
            self.read()
        return time.time()

    def type(self, keys):
        os.write(self.fd, keys)

    def quit(self):
        self.type(b"\x04")
        end = time.time() + 20
        while time.time() < end:  # it can't leave until what it printed has been read
            if not self.read(): break
        else:
            os.kill(self.pid, 9)
            check(False, "it quits")
        os.waitpid(self.pid, 0)


with tempfile.TemporaryDirectory() as work:
    work = os.path.realpath(work)
    ws, home = os.path.join(work, "ws"), os.path.join(work, "home")
    os.makedirs(ws), os.makedirs(home)
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    env = {"PATH": "/usr/bin:/bin", "HOME": home, "TERM": "xterm-256color", "ANTHROPIC_API_KEY": "test",
           "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{server.server_port}"}
    term = Terminal(ws, env)
    term.pump("›".encode(), "the prompt")
    term.out = b""
    term.type(b"go\r")
    one = term.pump(b"\x1b[2mpart-one \xc2\xb7", "the first line of output in the message box")
    two = term.pump("⎿ part-one".encode(), "the finished command")
    check(two - one > 0.7, "a command's output shows while it runs", str(two - one))
    for until, what in ((b"writing poem.txt", "the file being written"), (b"item", "the reply"), (b"changed", "the end")):
        term.pump(until, what)
    text = term.out.decode(errors="replace")
    for style in ("\x1b[1m", "\x1b[38;5;30m"): text = text.replace("\x1b[0m" + style, "")  # a run of one style may come in parts
    lines = [int(n) for n in re.findall(r"writing poem\.txt · (\d+) lines", text)]
    check(len(set(lines)) > 2 and lines == sorted(lines), "the lines of a file being written are counted", str(lines))
    drawn = "\x1b[1mdone\x1b[0m" in text and "\x1b[38;5;30mcode\x1b[0m" in text and "• item" in text and "**" not in text
    check(drawn, "markdown is drawn", text[-1500:])
    check(re.search(r"\d+\.\ds · 3 requests · in 3\.0k .* · out 300 · \$0\.\d+", text), "the turn's time, tokens and cost are shown",
          text[-800:])
    check("2 files changed" in text, "changes saved in the background are counted", text[-800:])
    # The prompt is redrawn all through the turn; only one drawn after its closing line takes Ctrl-D.
    term.pump(b"\x1b[1m" + "›".encode(), "the next prompt", after=term.out.rindex(b"3 requests"))
    term.quit()

    undone = subprocess.run([SERANE, "undo"], cwd=ws, env=env, capture_output=True, text=True)
    check(undone.returncode == 0 and not os.listdir(ws), "and undone", undone.stdout + undone.stderr + str(os.listdir(ws)))

    plain = subprocess.run([SERANE, "--no-mcp", "hi"], cwd=ws, env=env, capture_output=True, text=True)
    check("It is **done** with `code`" in plain.stdout, "output that isn't to a terminal keeps its markdown", plain.stdout)
print("all live tests passed")
