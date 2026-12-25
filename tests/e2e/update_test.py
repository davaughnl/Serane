"""Updating serane from a local release server, in both interfaces. argv: serane binary, and --pixel if it has
the pixel interface."""
import fcntl, hashlib, http.server, io, json, os, platform, pty, re, select, shutil, struct, subprocess, sys, tarfile
import tempfile, termios, threading, time

SERANE, PIXEL = os.path.abspath(sys.argv[1]), "--pixel" in sys.argv
NEW = "99.0.1"
COLS, ROWS, CW, CH = 100, 30, 10, 20


def check(ok, what, detail=""):
    if not ok:
        raise SystemExit(f"FAIL: {what}\n{detail}")
    print("ok:", what)


class Releases:
    """What GitHub serves for a release: the redirect to the latest one, an archive for each system, and their sums."""

    def __init__(self):
        script = f"#!/bin/sh\necho serane {NEW}\n".encode()
        out = io.BytesIO()
        with tarfile.open(fileobj=out, mode="w:gz") as tar:
            info = tarfile.TarInfo("serane/bin/serane")
            info.size, info.mode = len(script), 0o755
            tar.addfile(info, io.BytesIO(script))
        self.archive, self.broken, self.checks = out.getvalue(), False, 0
        releases = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a): pass

            def do_GET(self):
                name = self.path.rsplit("/", 1)[1]
                if self.path == "/latest":
                    releases.checks += 1
                    self.send_response(302)
                    self.send_header("location", f"/tag/v{NEW}")
                    self.send_header("content-length", "0")
                    return self.end_headers()
                if not self.path.startswith(f"/download/v{NEW}/"):
                    return self.send_error(404)
                sha = "0" * 64 if releases.broken else hashlib.sha256(releases.archive).hexdigest()
                names = [f"serane-{o}-{a}.tar.{x}" for o in ("macos", "linux") for a in ("arm64", "x86_64") for x in ("gz", "zst")]
                body = "".join(f"{sha}  {n}\n" for n in names).encode() if name == "SHA256SUMS" else releases.archive
                self.send_response(200)
                self.send_header("content-length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.url = f"http://127.0.0.1:{self.server.server_port}"


class Session:
    def __init__(self, exe, home, releases, pixel=False, **more):
        self.raw = b""
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            env = {"PATH": f"{os.path.dirname(exe)}:/usr/bin:/bin", "HOME": home, "TERM": "xterm-256color", "NO_MOTION": "1",
                   "SERANE_UI": "pixel" if pixel else "plain", "ANTHROPIC_API_KEY": "test",
                   "ANTHROPIC_BASE_URL": "http://127.0.0.1:9", "SERANE_RELEASES": releases.url, **more}
            os.chdir(home)
            time.sleep(0.1)  # until the size is set
            os.execve(exe, [exe, "--no-mcp"], env)
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, COLS * CW, ROWS * CH))

    def send(self, s):
        os.write(self.fd, s.encode())

    def until(self, cond, what, seconds=20):
        end = time.time() + seconds
        while not cond():
            if time.time() > end:
                raise SystemExit(f"FAIL: timed out waiting for {what}\n{self.raw[-1500:]!r}")
            self.pump(0.05)

    def pump(self, seconds):
        end = time.time() + seconds
        while (left := end - time.time()) > 0:
            if not select.select([self.fd], [], [], left)[0]:
                return
            try:
                data = os.read(self.fd, 1 << 16)
            except OSError:
                return
            self.raw += data
            for m in re.finditer(rb"\x1b_G([^;]*);", data):  # what a terminal with kitty graphics answers
                keys = dict(kv.split(b"=") for kv in m[1].split(b",") if b"=" in kv)
                if keys.get(b"a") == b"q":
                    self.send(f"\x1b_Gi={keys[b'i'].decode()};{'OK' if keys.get(b't') == b'd' else 'EBADF:no'}\x1b\\")
            if b"\x1b[16t" in data: self.send(f"\x1b[6;{CH};{CW}t")
            if re.search(rb"\x1b\[c", data): self.send("\x1b[?62;4c")

    def end(self):
        self.send("\x04")
        self.until(lambda: os.waitpid(self.pid, os.WNOHANG)[0], "serane to exit")
        os.close(self.fd)


def installed(exe):
    return subprocess.run([exe, "--version"], capture_output=True, text=True).stdout.strip()


def main():
    releases = Releases()
    with tempfile.TemporaryDirectory() as tmp:
        tmp = os.path.realpath(tmp)

        def machine(name):  # a home folder with a copy of serane on PATH, as cmake --install makes
            home = os.path.join(tmp, name)
            exe = os.path.join(home, "bin", "serane")
            os.makedirs(os.path.dirname(exe))
            shutil.copy2(SERANE, exe)
            return home, exe

        home, exe = machine("text")
        old = installed(exe)
        found = os.path.join(home, ".serane", "update.json")
        s = Session(exe, home, releases)
        s.until(lambda: os.path.exists(found), "the check")
        check(json.load(open(found))["latest"] == NEW, "a session looks for a new version")
        s.end()
        s = Session(exe, home, releases)
        s.until(lambda: f"v{NEW} is available".encode() in s.raw, "the notice")
        check(b"/update installs it" in s.raw and releases.checks == 1, "the next one says so, without asking again", str(releases.checks))

        releases.broken = True
        s.send("/update\r")
        s.until(lambda: b"couldn't update" in s.raw, "the failure")
        check(b"doesn't match its checksum" in s.raw and installed(exe) == old, "a damaged download isn't installed")
        releases.broken = False
        s.send("/update\r")
        s.until(lambda: b"is installed" in s.raw, "the installation")
        check(installed(exe) == f"serane {NEW}" and os.path.islink(exe), "/update installs it")
        s.end()

        home, exe = machine("off")
        checks = releases.checks
        s = Session(exe, home, releases, SERANE_UPDATE_CHECK="off")
        s.until(lambda: "›".encode() in s.raw, "the prompt")
        s.pump(0.5)
        s.end()
        check(releases.checks == checks, "SERANE_UPDATE_CHECK=off doesn't look")

        if PIXEL:
            home, exe = machine("pixel")
            s = Session(exe, home, releases, pixel=True)
            s.until(lambda: os.path.exists(os.path.join(home, ".serane", "update.json")), "the check in the pixel interface")
            s.pump(0.5)
            s.send("/update\r")
            s.until(lambda: installed(exe) == f"serane {NEW}", "the installation from the pixel interface")
            check(True, "the pixel interface installs it, and keeps running")
            s.pump(0.5)
            s.end()


main()
