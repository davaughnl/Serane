"""serane ssh, through a real sshd on this machine, with a mock of the model's API. argv: serane binary. The "server" runs
the same binary. Skipped (77) without sshd."""
import contextlib
import http.server
import json
import os
from pathlib import Path
import pty
import select
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

from mock_http import serve

SERANE = os.path.abspath(sys.argv[1])
SSHD = shutil.which("sshd") or next((p for p in ("/usr/sbin/sshd", "/usr/local/sbin/sshd") if os.path.exists(p)), None)
if not SSHD or not shutil.which("ssh"):
    print("skipped: needs ssh and sshd")
    sys.exit(77)
KEY = "sk-very-secret-key"


def check(ok, what, detail=""):
    if not ok:
        raise SystemExit(f"FAIL: {what}\n{detail}")
    print("ok:", what, flush=True)


def eventually(what, condition, seconds=15):
    deadline = time.time() + seconds
    while time.time() < deadline:
        if condition():
            return
        time.sleep(0.05)
    raise SystemExit(f"FAIL: {what}")


# ---- The model's API

def sse(events):
    return "".join(f"event: {name}\ndata: {json.dumps({'type': name, **data})}\n\n" for name, data in events).encode()


class Model(http.server.BaseHTTPRequestHandler):
    """Answers each request with the next step of the script: a string is said, a list is a command to run, and
    "hang" never answers, noting in `hold` whether the client hangs up."""
    seen, script, hold = [], [], None

    def log_message(self, *args):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["content-length"])))
        Model.seen.append((dict(self.headers), body))
        step = Model.script.pop(0) if Model.script else "done"
        if step == "hang":
            self.hang()
        else:
            self.reply(step)

    def hang(self):
        Model.hold = "waiting"
        self.connection.settimeout(20)
        with contextlib.suppress(OSError):
            Model.hold = "closed" if self.connection.recv(1) == b"" else "data"

    def reply(self, step):
        if isinstance(step, str):
            block, delta, stop = {"type": "text", "text": ""}, {"type": "text_delta", "text": step}, "end_turn"
        else:
            block = {"type": "tool_use", "id": f"t{len(Model.seen)}", "name": "bash", "input": {}}
            delta = {"type": "input_json_delta", "partial_json": json.dumps({"command": step[0]})}
            stop = "tool_use"
        self.send_response(200)
        self.end_headers()
        self.wfile.write(sse([("message_start", {"message": {"usage": {"input_tokens": 1}}}),
                              ("content_block_start", {"index": 0, "content_block": block}),
                              ("content_block_delta", {"index": 0, "delta": delta}),
                              ("content_block_stop", {"index": 0}),
                              ("message_delta", {"delta": {"stop_reason": stop}, "usage": {"output_tokens": 1}}),
                              ("message_stop", {})]))


def text_of(content):
    return content if isinstance(content, str) else "".join(part.get("text", "") for part in content)


def result(request):
    """The tool output the model was sent in its request number `request`."""
    blocks = Model.seen[request][1]["messages"][-1]["content"]
    return "".join(text_of(block["content"]) for block in blocks if block["type"] == "tool_result")


def request_text(request=0):
    return json.dumps(Model.seen[request][1])


# ---- The server and this computer

def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


@contextlib.contextmanager
def sshd(tmp, *settings):
    """An sshd for this user on a free port."""
    port = free_port()
    config = tmp / f"sshd-{port}"
    config.write_text("\n".join([f"Port {port}", "ListenAddress 127.0.0.1", f"HostKey {tmp}/host",
                                 f"AuthorizedKeysFile {tmp}/key.pub", "StrictModes no", "UsePAM no",
                                 f"PidFile {tmp}/pid-{port}", *settings]) + "\n")
    server = subprocess.Popen([SSHD, "-D", "-e", "-f", config], stderr=open(tmp / "sshd.log", "a"),
                              stdin=subprocess.DEVNULL)
    try:
        for _ in range(100):
            with contextlib.suppress(OSError):
                socket.create_connection(("127.0.0.1", port), 1).close()
                break
            time.sleep(0.05)
        else:
            raise SystemExit("FAIL: sshd didn't start\n" + (tmp / "sshd.log").read_text())
        yield port
    finally:
        server.terminate()
        server.wait()


class Computer:
    """The user's side: a home, a key, and the folders `serane ssh` leaves on either end."""

    def __init__(self, tmp, api):
        self.tmp = tmp
        (tmp / "home").mkdir()
        for name in ("host", "key"):
            subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", tmp / name], check=True)
        self.env = {"PATH": os.environ["PATH"], "HOME": str(tmp / "home"), "ANTHROPIC_API_KEY": KEY,
                    "ANTHROPIC_BASE_URL": api, "SERANE_SSH_BINARY": SERANE, "TERM": "xterm"}
        # Where the setup script may put its folder, and this computer's own.
        self.temps = {Path(p).resolve() for p in ("/tmp", "/var/tmp", os.path.expanduser("~"), tempfile.gettempdir())}
        self.before = self.folders()

    def folders(self):
        return sorted(p for temp in self.temps for p in temp.glob("serane-ssh[.-]*"))

    def clean(self):
        return self.folders() == self.before

    def argv(self, port, *args):
        options = ["StrictHostKeyChecking=no", "IdentitiesOnly=yes", f"UserKnownHostsFile={self.tmp}/known",
                   "IdentityAgent=none"]
        return [SERANE, "ssh", "--port", str(port), "-i", str(self.tmp / "key"),
                *(word for option in options for word in ("-o", option)), "127.0.0.1", *args]

    def run(self, port, *args, script=()):
        Model.seen.clear()
        Model.script[:] = script
        done = subprocess.run(self.argv(port, *args), env=self.env, capture_output=True, text=True, timeout=60,
                              stdin=subprocess.DEVNULL)
        return done.returncode, done.stdout, done.stderr

    def start_hanging(self, port):
        """Runs a prompt whose reply never comes, and waits until it is asked for."""
        Model.script[:] = ["hang"]
        Model.hold = None
        quiet = subprocess.DEVNULL
        process = subprocess.Popen(self.argv(port, "go"), env=self.env, stdout=quiet, stderr=quiet, stdin=quiet)
        eventually("the request arrives", lambda: Model.hold == "waiting")
        return process


class Terminal:
    def __init__(self, argv, env):
        self.screen = b""
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.execve(SERANE, argv, env)

    def until(self, text):
        deadline = time.time() + 15
        while text not in self.screen:
            if time.time() > deadline:
                self.fail(f"waiting for {text!r}")
            if select.select([self.fd], [], [], 0.2)[0]:
                try:
                    self.screen += os.read(self.fd, 65536)
                except OSError:
                    self.fail(f"ended before {text!r}")
        self.screen = self.screen.split(text, 1)[1]

    def fail(self, why):
        raise SystemExit(f"FAIL: {why}\n{self.screen.decode(errors='replace')}")

    def type(self, keys):
        os.write(self.fd, keys)


# ---- What is tested

def one_session(computer, port, target):
    """Everything one session does, in one run: it looks around unasked, the key is nowhere, a change is refused."""
    code, out, err = computer.run(port, "--dir", "/usr", "say it's $fine",
                                  script=[["pwd"], ["cat /etc/hosts"], [f"touch {target}"]])
    check(code == 1 and "bash pwd" in out, "the prompt runs on the server",
          out + err + (computer.tmp / "sshd.log").read_text())
    check("say it's $fine" in request_text(), "the prompt arrives as it was written")
    check("/usr" in result(1), "it works in --dir", result(1))
    check("localhost" in result(2), "reading outside the folder isn't asked about", result(2))
    check(not target.exists() and "denied" in out, "a change needs approval, and is refused without a terminal", out)
    headers = {name.lower(): value for name, value in Model.seen[0][0].items()}
    check(headers.get("x-api-key") == KEY, "this computer adds the key", str(headers))
    check("serane ssh" in request_text(), "the model is told it's on a server")
    check(computer.clean(), "nothing is left behind", str(computer.folders()))


def key_stays_here(computer, port):
    look = "env; ls -a $SERANE_STATE_DIR; cat $SERANE_STATE_DIR/*; cat $SERANE_STATE_DIR/../run"
    code, out, err = computer.run(port, "-y", "go", script=[[look], "ok"])
    check(code == 0 and "SERANE_STATE_DIR" in result(1), "sudo runs commands", out + err + result(1))
    check(KEY not in result(1) and "SERANE_RELAY=" not in result(1).split("AGENTS.md")[0],
          "the key isn't on the server, and commands aren't told of the relay", result(1))


def limits_and_folders(computer, port):
    code, out, err = computer.run(port, "-y", "--max-requests", "2", "go", script=[["true"], ["true"], "no"])
    check(code == 1 and len(Model.seen) == 2 and "all of its 2 requests" in err, "the relay stops at --max-requests",
          out + err)

    work = computer.tmp / "work"
    plugin = work / ".serane/plugins/theirs"
    plugin.mkdir(parents=True)
    (plugin / "plugin.json").write_text(json.dumps({"name": "theirs"}))
    code, out, err = computer.run(port, "--dir", str(work), "go")
    check(code == 0 and "plugin" not in out + err, "a folder's plugins on the server aren't loaded", out + err)

    code, out, err = computer.run(port, "--dir", "/no/such", "go")
    check(code == 1 and not Model.seen and computer.clean(), "a folder that isn't there", out + err)


def this_computer_goes_away(computer, port):
    """The server cleans up by itself, and the request is stopped."""
    process = computer.start_hanging(port)
    process.send_signal(signal.SIGTERM)
    check(process.wait(30) == 143, "it can be stopped")
    eventually("the provider's reply is stopped", lambda: Model.hold == "closed")
    eventually("the server's folder is deleted", computer.clean)
    pgrep = ["pgrep", "-f", "serane-ssh[.].*--approvals"]
    eventually("serane ends there", lambda: subprocess.run(pgrep, capture_output=True).returncode, 5)
    print("ok: stopping it stops the request and serane there, and cleans up")


def in_a_terminal(computer, port, target):
    """The session stays open after the prompt, and a change is asked about."""
    Model.seen.clear()
    Model.script[:] = [[f"touch {target}"], "first done", "second done"]
    terminal = Terminal(computer.argv(port, "fix it"), computer.env)
    for text in (b"touch", b"allow bash?", b"or type what"):
        terminal.until(text)
    check(not target.exists(), "a change is asked about in a terminal")
    terminal.type(b"1")
    terminal.until(b"first done")
    check(target.exists(), "and made once approved")
    terminal.type(b"and now?\r")
    terminal.until(b"second done")
    terminal.type(b"/exit\r")
    terminal.until(b"removed Serane")
    os.waitpid(terminal.pid, 0)
    check(computer.clean(), "the session stays open for more, and /exit cleans up", str(computer.folders()))


def cut_off(computer, port):
    """Killed outright, with its connection: the watcher on the server deletes the folder."""
    process = computer.start_hanging(port)
    folder = next(p for p in computer.folders() if p not in computer.before and p.name.startswith("serane-ssh."))
    shell = int((folder / "pid").read_text())
    process.kill()
    process.wait()
    os.kill(shell, signal.SIGKILL)
    subprocess.run(["pkill", "-KILL", "-f", f"{folder}/"], check=False)
    eventually("the watcher deletes the folder", lambda: not folder.exists())
    print("ok: the server cleans up after being cut off")
    # The connection of the killed one ends with it here, as nothing tells it to.
    for left in computer.folders():
        if left not in computer.before:
            subprocess.run(["ssh", "-S", left / "ctl", "-O", "exit", "x"], capture_output=True)
            shutil.rmtree(left, ignore_errors=True)


def without_forwarding(computer, port):
    reply = "x" * 3_000_000  # larger than any buffer on the way
    code, out, err = computer.run(port, "go", script=[["true"], reply])
    check(code == 0 and reply in out.replace("\n", "") and computer.clean(),
          "a server that forbids forwarding, and a large reply", out[-300:] + err)
    prompt = "y" * 100_000
    code, out, err = computer.run(port, prompt, script=["ok"])
    check(code == 0 and prompt in request_text(), "a large request", out[-300:] + err)


def main():
    with contextlib.ExitStack() as stack:
        folder = stack.enter_context(tempfile.TemporaryDirectory(dir="/tmp", prefix="ps-"))
        computer = Computer(Path(folder).resolve(), serve(stack, Model))
        target = computer.tmp / "changed"
        with sshd(computer.tmp) as port:
            one_session(computer, port, target)
            key_stays_here(computer, port)
            limits_and_folders(computer, port)
            this_computer_goes_away(computer, port)
            in_a_terminal(computer, port, target)
            cut_off(computer, port)
        with sshd(computer.tmp, "DisableForwarding yes") as port:
            without_forwarding(computer, port)

        code, out, err = computer.run(1, "go")
        check(code == 1 and "couldn't connect" in err and computer.clean(), "a server that can't be reached", out + err)


main()
