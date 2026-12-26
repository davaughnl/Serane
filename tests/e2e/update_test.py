"""Updating serane from a local release server. argv: serane binary."""
import hashlib, http.server, io, json, os, shutil, subprocess, sys, tarfile, tempfile, threading, types

from terminal_test import Terminal, check, until

SERANE = os.path.abspath(sys.argv[1])
NEW = "99.0.1"
ARCHIVES = [f"serane-{o}-{a}.tar.{x}" for o in ("macos", "linux") for a in ("arm64", "x86_64") for x in ("gz", "zst")]


def archive():
    """A release whose serane only says its version."""
    script = f"#!/bin/sh\necho serane {NEW}\n".encode()
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode="w:gz") as tar:
        info = tarfile.TarInfo("serane/bin/serane")
        info.size, info.mode = len(script), 0o755
        tar.addfile(info, io.BytesIO(script))
    return out.getvalue()


class Handler(http.server.BaseHTTPRequestHandler):
    """What GitHub serves for a release: the redirect to the latest one, an archive for each system, and their sums."""

    def log_message(self, *a): pass

    def answer(self, status, body=b"", **headers):
        self.send_response(status)
        for name, value in {**headers, "content-length": str(len(body))}.items():
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        releases = self.server.releases
        if self.path == "/latest":
            releases.checks += 1
            return self.answer(302, location=f"/tag/v{NEW}")
        if not self.path.startswith(f"/download/v{NEW}/"):
            return self.send_error(404)
        if not self.path.endswith("/SHA256SUMS"):
            return self.answer(200, releases.archive)
        sha = "0" * 64 if releases.broken else hashlib.sha256(releases.archive).hexdigest()
        self.answer(200, "".join(f"{sha}  {name}\n" for name in ARCHIVES).encode())


class Releases:
    def __init__(self):
        self.archive, self.broken, self.checks = archive(), False, 0
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        server.daemon_threads, server.releases = True, self
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.url = f"http://127.0.0.1:{server.server_port}"


class Session(Terminal):
    """The installed serane at `exe`, in a terminal."""

    def __init__(self, exe, home, releases, **more):
        env = {"PATH": f"{os.path.dirname(exe)}:/usr/bin:/bin", "ANTHROPIC_API_KEY": "test",
               "ANTHROPIC_BASE_URL": "http://127.0.0.1:9", "SERANE_RELEASES": releases.url, **more}
        no_model = types.SimpleNamespace(server=types.SimpleNamespace(server_port=9))
        super().__init__(no_model, home, home, env=env, exe=exe)

    def wait(self, cond, what):
        until(cond, what, seconds=20, pump=self.pump)

    def drawn(self, text, what):
        self.wait(lambda: text.encode() in self.raw, what)

    def end(self):
        self.send("\x04")
        self.wait(self.exited, "serane to exit")
        os.close(self.fd)


def installed(exe):
    return subprocess.run([exe, "--version"], capture_output=True, text=True).stdout.strip()


def machine(root, name):
    """A home folder with a copy of serane on PATH, as cmake --install makes."""
    home = os.path.join(root, name)
    exe = os.path.join(home, "bin", "serane")
    os.makedirs(os.path.dirname(exe))
    shutil.copy2(SERANE, exe)
    return home, exe


def checks_and_installs(root, releases):
    home, exe = machine(root, "text")
    old = installed(exe)
    found = os.path.join(home, ".serane", "update.json")
    s = Session(exe, home, releases)
    s.wait(lambda: os.path.exists(found), "the check")
    with open(found) as f:
        check(json.load(f)["latest"] == NEW, "a session looks for a new version")
    s.end()
    s = Session(exe, home, releases)
    s.drawn(f"v{NEW} is available", "the notice")
    check(b"/update installs it" in s.raw and releases.checks == 1, "the next one says so, without asking again", str(releases.checks))

    releases.broken = True
    s.send("/update\r")
    s.drawn("couldn't update", "the failure")
    check(b"doesn't match its checksum" in s.raw and installed(exe) == old, "a damaged download isn't installed")
    releases.broken = False
    s.send("/update\r")
    s.drawn("is installed", "the installation")
    check(installed(exe) == f"serane {NEW}" and os.path.islink(exe), "/update installs it")
    s.end()


def can_be_turned_off(root, releases):
    home, exe = machine(root, "off")
    before = releases.checks
    s = Session(exe, home, releases, SERANE_UPDATE_CHECK="off")
    s.drawn("›", "the prompt")
    s.pump(0.5)
    s.end()
    check(releases.checks == before, "SERANE_UPDATE_CHECK=off doesn't look")


def formula_needs_every_checksum(root):
    sums = os.path.join(root, "SHA256SUMS")
    script = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../packaging/homebrew/formula.sh")
    for missing in (name for name in ARCHIVES if name.endswith(".gz")):
        with open(sums, "w") as f:
            f.writelines(f"0  {name}\n" for name in ARCHIVES if name != missing)
        run = subprocess.run(["sh", script, "1.0.0", sums], capture_output=True, text=True)
        check(run.returncode != 0 and not run.stdout, f"no Homebrew formula without {missing}", run.stdout)


def main():
    releases = Releases()
    with tempfile.TemporaryDirectory() as tmp:
        root = os.path.realpath(tmp)
        checks_and_installs(root, releases)
        can_be_turned_off(root, releases)
        formula_needs_every_checksum(root)


main()
