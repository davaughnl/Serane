"""Getting Playwright the first time browser control is used, from a local release server. Needs no Chrome, Node.js or
network: a stand-in for node reports what it was started with. argv: pikachu binary, repository."""
import hashlib, http.server, json, os, shutil, subprocess, sys, tarfile, tempfile, threading

PIKACHU, REPO = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
NODE = '''#!/usr/bin/env python3
import json, os, sys
with open(os.environ["HOME"] + "/started", "a") as f: f.write(os.environ["PIKACHU_PLAYWRIGHT"] + "\\n")
for line in sys.stdin:
    m = json.loads(line)
    if "id" not in m: continue
    result = {"tools": [{"name": "browser", "description": "x", "inputSchema": {"type": "object", "properties": {"action": {"type": "string"}}}}]}
    if m["method"] == "initialize": result = {"protocolVersion": m["params"]["protocolVersion"], "capabilities": {"tools": {}}, "serverInfo": {"name": "b", "version": "1"}}
    print(json.dumps({"jsonrpc": "2.0", "id": m["id"], "result": result}), flush=True)
'''


def check(ok, what, detail=""):
    if not ok:
        raise SystemExit(f"FAIL: {what}\n{detail}")
    print("ok:", what)


with tempfile.TemporaryDirectory() as work:
    work = os.path.realpath(work)
    def folder(name):
        os.makedirs(os.path.join(work, name))
        return os.path.join(work, name)
    # Installed as a release is, without npm's copy.
    exe = os.path.join(folder("app/bin"), "pikachu")
    shutil.copy(PIKACHU, exe)
    shutil.copy(os.path.join(REPO, "automation/browser.mjs"), folder("app/libexec/pikachu"))
    bin_dir, home, ws = folder("bin"), folder("home"), folder("ws")
    with open(f"{bin_dir}/node", "w") as f: f.write(NODE)
    os.chmod(f"{bin_dir}/node", 0o755)
    module = folder("release/playwright-core")
    with open(f"{module}/index.mjs", "w") as f: f.write("export const chromium = 1\n")
    archive = os.path.join(work, "archive")
    with tarfile.open(archive, "w:gz") as tar: tar.add(module, "playwright-core")
    data = open(archive, "rb").read()
    state = {"sum": "0" * 64, "gets": []}
    version = subprocess.run([exe, "--version"], capture_output=True, text=True).stdout.split()[1]

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *a): pass

        def send(self, body, code=200):
            self.send_response(code)
            self.send_header("content-length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            state["gets"].append(self.path)
            if self.path == f"/download/v{version}/pikachu-browser.tar.gz": self.send(data)
            elif self.path == f"/download/v{version}/SHA256SUMS": self.send(f"{state['sum']}  pikachu-browser.tar.gz\n".encode())
            else: self.send(b"", 404)

        def do_POST(self):
            self.rfile.read(int(self.headers["content-length"]))
            events = [{"type": "message_start", "message": {"usage": {"input_tokens": 1}}},
                      {"type": "content_block_start", "index": 0, "content_block": {"type": "text", "text": ""}},
                      {"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": "hello"}},
                      {"type": "content_block_stop", "index": 0},
                      {"type": "message_delta", "delta": {"stop_reason": "end_turn"}, "usage": {"output_tokens": 1}}, {"type": "message_stop"}]
            self.send("".join(f"event: {e['type']}\ndata: {json.dumps(e)}\n\n" for e in events).encode())

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{server.server_port}"

    def run(*flags, releases=url):
        env = {"PATH": f"{bin_dir}:{os.environ['PATH']}", "HOME": home, "ANTHROPIC_API_KEY": "test", "ANTHROPIC_BASE_URL": url,
               "PIKACHU_RELEASES": releases}
        p = subprocess.run([exe, "--no-mcp", *flags, "hi"], cwd=ws, env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=60)
        return p.returncode, p.stdout + p.stderr

    def left():
        return sorted(n for n in os.listdir(f"{home}/.pikachu") if "playwright" in n or "download" in n)

    code, out = run()
    check(code == 0 and not state["gets"] and not left(), "nothing is downloaded without --browser", out)
    code, out = run("--browser")
    check(code != 0 and "doesn't match its checksum" in out and not left(), "a file that isn't the release's is refused", out + str(left()))
    code, out = run("--browser", releases=url + "/none")
    check(code != 0 and "couldn't download" in out and "npm ci" in out and not left(), "a missing release is explained", out)
    state["sum"], state["gets"] = hashlib.sha256(data).hexdigest(), []
    code, out = run("--browser")
    check(code == 0 and "downloading Playwright" in out and "hello" in out and len(left()) == 1, "the first use downloads it", out + str(left()))
    started = open(f"{home}/started").read().split()
    check(started == [f"{home}/.pikachu/{left()[0]}/index.mjs"], "and the helper is told where it is", str(started))
    state["gets"] = []
    code, out = run("--browser")
    check(code == 0 and not state["gets"] and "downloading" not in out, "later uses don't", out)
print("all Playwright tests passed")
