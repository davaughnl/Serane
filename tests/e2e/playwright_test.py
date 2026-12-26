"""Getting Playwright the first time browser control is used, from a local release server. Needs no Chrome, Node.js or
network: a stand-in for node reports what it was started with. argv: serane binary, repository."""
import hashlib, http.server, json, os, shutil, subprocess, sys, tarfile, tempfile, threading

SERANE, REPO = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
# An MCP server in node's place: notes where Playwright is, then offers one "browser" tool.
NODE = '''#!/usr/bin/env python3
import json, os, sys
with open(os.environ["HOME"] + "/started", "a") as log:
    log.write(os.environ["SERANE_PLAYWRIGHT"] + "\\n")
schema = {"type": "object", "properties": {"action": {"type": "string"}}}
tools = {"tools": [{"name": "browser", "description": "x", "inputSchema": schema}]}
for line in sys.stdin:
    request = json.loads(line)
    if "id" not in request:
        continue
    result = tools
    if request["method"] == "initialize":
        result = {"protocolVersion": request["params"]["protocolVersion"], "capabilities": {"tools": {}},
                  "serverInfo": {"name": "b", "version": "1"}}
    print(json.dumps({"jsonrpc": "2.0", "id": request["id"], "result": result}), flush=True)
'''
# What the model says to every request.
EVENTS = [
    {"type": "message_start", "message": {"usage": {"input_tokens": 1}}},
    {"type": "content_block_start", "index": 0, "content_block": {"type": "text", "text": ""}},
    {"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": "hello"}},
    {"type": "content_block_stop", "index": 0},
    {"type": "message_delta", "delta": {"stop_reason": "end_turn"}, "usage": {"output_tokens": 1}},
    {"type": "message_stop"},
]
HELLO = "".join(f"event: {e['type']}\ndata: {json.dumps(e)}\n\n" for e in EVENTS).encode()


def check(ok, what, detail=""):
    if not ok:
        raise SystemExit(f"FAIL: {what}\n{detail}")
    print("ok:", what)


class Handler(http.server.BaseHTTPRequestHandler):
    """Both the release downloads and the model."""

    def log_message(self, *a): pass

    def send(self, body, code=200):
        self.send_response(code)
        self.send_header("content-length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        self.server.gets.append(self.path)
        body = self.server.files.get(self.path)
        if body is None:
            self.send(b"", 404)
        else:
            self.send(body)

    def do_POST(self):
        self.rfile.read(int(self.headers["content-length"]))
        self.send(HELLO)


class Install:
    """serane installed as a release is, without npm's copy of Playwright, and a place to run it."""

    def __init__(self, work):
        self.work = work
        self.exe = os.path.join(self.folder("app/bin"), "serane")
        shutil.copy(SERANE, self.exe)
        shutil.copy(os.path.join(REPO, "automation/browser.mjs"), self.folder("app/libexec/serane"))
        self.bin, self.home, self.ws = self.folder("bin"), self.folder("home"), self.folder("ws")
        with open(f"{self.bin}/node", "w") as f:
            f.write(NODE)
        os.chmod(f"{self.bin}/node", 0o755)
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.gets, self.server.files = [], {}
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.url = f"http://127.0.0.1:{self.server.server_port}"

    def folder(self, name):
        path = os.path.join(self.work, name)
        os.makedirs(path)
        return path

    def publish(self):
        """Puts this version's Playwright on the release server, with a wrong checksum. Returns the archive."""
        module = self.folder("release/playwright-core")
        with open(f"{module}/index.mjs", "w") as f:
            f.write("export const chromium = 1\n")
        archive = os.path.join(self.work, "archive")
        with tarfile.open(archive, "w:gz") as tar:
            tar.add(module, "playwright-core")
        with open(archive, "rb") as f:
            data = f.read()
        version = subprocess.run([self.exe, "--version"], capture_output=True, text=True).stdout.split()[1]
        self.release = f"/download/v{version}"
        self.server.files[f"{self.release}/serane-browser.tar.gz"] = data
        self.checksum("0" * 64)
        return data

    def checksum(self, digest):
        self.server.files[f"{self.release}/SHA256SUMS"] = f"{digest}  serane-browser.tar.gz\n".encode()

    def run(self, *flags, releases=None):
        env = {"PATH": f"{self.bin}:{os.environ['PATH']}", "HOME": self.home, "ANTHROPIC_API_KEY": "test",
               "ANTHROPIC_BASE_URL": self.url, "SERANE_RELEASES": releases or self.url}
        self.server.gets.clear()
        p = subprocess.run([self.exe, "--no-mcp", *flags, "hi"], cwd=self.ws, env=env, stdin=subprocess.DEVNULL,
                           capture_output=True, text=True, timeout=60)
        return p.returncode, p.stdout + p.stderr

    def downloaded(self):
        return sorted(n for n in os.listdir(f"{self.home}/.serane") if "playwright" in n or "download" in n)


def test_downloads(app):
    data = app.publish()
    code, out = app.run()
    check(code == 0 and not app.server.gets and not app.downloaded(), "nothing is downloaded without --browser", out)
    code, out = app.run("--browser")
    check(code != 0 and "doesn't match its checksum" in out and not app.downloaded(),
          "a file that isn't the release's is refused", out + str(app.downloaded()))
    code, out = app.run("--browser", releases=app.url + "/none")
    check(code != 0 and "couldn't download" in out and "npm ci" in out and not app.downloaded(), "a missing release is explained", out)

    app.checksum(hashlib.sha256(data).hexdigest())
    code, out = app.run("--browser")
    check(code == 0 and "downloading Playwright" in out and "hello" in out and len(app.downloaded()) == 1,
          "the first use downloads it", out + str(app.downloaded()))
    with open(f"{app.home}/started") as f:
        started = f.read().split()
    check(started == [f"{app.home}/.serane/{app.downloaded()[0]}/index.mjs"], "and the helper is told where it is", str(started))
    code, out = app.run("--browser")
    check(code == 0 and not app.server.gets and "downloading" not in out, "later uses don't", out)


with tempfile.TemporaryDirectory() as work:
    test_downloads(Install(os.path.realpath(work)))
print("all Playwright tests passed")
