"""serane ssh, through a real sshd on this machine, with a mock of the model's API. argv: serane binary. The "server" runs
the same binary. Skipped (77) without sshd."""
import contextlib, http.server, json, os, pathlib, pty, select, shutil, signal, socket, subprocess, sys, tempfile, threading, time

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


class Model(http.server.BaseHTTPRequestHandler):
    seen, script, hold = [], [], None

    def log_message(self, *a): pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["content-length"])))
        Model.seen.append((dict(self.headers), body))
        step = Model.script.pop(0) if Model.script else "done"
        if step == "hang":
            Model.hold = "waiting"
            self.connection.settimeout(20)
            with contextlib.suppress(OSError):
                Model.hold = "closed" if self.connection.recv(1) == b"" else "data"
            return
        if isinstance(step, str):
            block, delta, stop = {"type": "text", "text": ""}, {"type": "text_delta", "text": step}, "end_turn"
        else:
            block = {"type": "tool_use", "id": f"t{len(Model.seen)}", "name": "bash", "input": {}}
            delta, stop = {"type": "input_json_delta", "partial_json": json.dumps({"command": step[0]})}, "tool_use"
        events = [("message_start", {"message": {"usage": {"input_tokens": 1}}}), ("content_block_start", {"index": 0, "content_block": block}),
                  ("content_block_delta", {"index": 0, "delta": delta}), ("content_block_stop", {"index": 0}),
                  ("message_delta", {"delta": {"stop_reason": stop}, "usage": {"output_tokens": 1}}), ("message_stop", {})]
        self.send_response(200)
        self.end_headers()
        self.wfile.write("".join(f"event: {e}\ndata: {json.dumps({'type': e, **d})}\n\n" for e, d in events).encode())


def result(n):
    content = Model.seen[n][1]["messages"][-1]["content"]
    return "".join(b["content"] if isinstance(b["content"], str) else "".join(x.get("text", "") for x in b["content"])
                   for b in content if b["type"] == "tool_result")


def eventually(what, true, seconds=15):
    end = time.time() + seconds
    while time.time() < end:
        if true(): return
        time.sleep(0.05)
    raise SystemExit(f"FAIL: {what}")


@contextlib.contextmanager
def server(tmp, *settings):
    """An sshd for this user on a free port."""
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    conf = tmp / f"sshd-{port}"
    conf.write_text("\n".join([f"Port {port}", "ListenAddress 127.0.0.1", f"HostKey {tmp}/host", f"AuthorizedKeysFile {tmp}/key.pub",
                               "StrictModes no", "UsePAM no", f"PidFile {tmp}/pid-{port}", *settings]) + "\n")
    p = subprocess.Popen([SSHD, "-D", "-e", "-f", conf], stderr=open(tmp / "sshd.log", "a"), stdin=subprocess.DEVNULL)
    try:
        for _ in range(100):
            with contextlib.suppress(OSError):
                socket.create_connection(("127.0.0.1", port), 1).close()
                break
            time.sleep(0.05)
        else: raise SystemExit("FAIL: sshd didn't start\n" + (tmp / "sshd.log").read_text())
        yield port
    finally:
        p.terminate()
        p.wait()


with contextlib.ExitStack() as stack:
    tmp = pathlib.Path(stack.enter_context(tempfile.TemporaryDirectory(dir="/tmp", prefix="ps-"))).resolve()
    (tmp / "home").mkdir()
    for k in ("host", "key"): subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", tmp / k], check=True)
    env = {"PATH": os.environ["PATH"], "HOME": str(tmp / "home"), "ANTHROPIC_API_KEY": KEY, "ANTHROPIC_BASE_URL": serve(stack, Model),
           "SERANE_SSH_BINARY": SERANE, "TERM": "xterm"}

    def argv(port, *args):
        return [SERANE, "ssh", "--port", str(port), "-i", str(tmp / "key"), "-o", "StrictHostKeyChecking=no", "-o", "IdentitiesOnly=yes",
                "-o", f"UserKnownHostsFile={tmp}/known", "-o", "IdentityAgent=none", "127.0.0.1", *args]

    def run(port, *args, script=()):
        Model.seen.clear()
        Model.script[:] = script
        p = subprocess.run(argv(port, *args), env=env, capture_output=True, text=True, timeout=60, stdin=subprocess.DEVNULL)
        return p.returncode, p.stdout, p.stderr

    # Where the setup script may put its folder, and this computer's own.
    temps = {pathlib.Path(p).resolve() for p in ("/tmp", "/var/tmp", os.path.expanduser("~"), tempfile.gettempdir())}
    def left(): return sorted(p for d in temps for p in d.glob("serane-ssh[.-]*"))

    before = left()
    with server(tmp) as port:
        # Everything one session does, in one run: it looks around unasked, the key is nowhere, a change is refused.
        target = tmp / "changed"
        code, out, err = run(port, "--dir", "/usr", "say it's $fine", script=[["pwd"], ["cat /etc/hosts"], [f"touch {target}"]])
        check(code == 1 and "bash pwd" in out, "the prompt runs on the server", out + err + (tmp / "sshd.log").read_text())
        check("say it's $fine" in json.dumps(Model.seen[0][1]), "the prompt arrives as it was written")
        check("/usr" in result(1), "it works in --dir", result(1))
        check("localhost" in result(2), "reading outside the folder isn't asked about", result(2))
        check(not target.exists() and "denied" in out, "a change needs approval, and is refused without a terminal", out)
        h = {k.lower(): v for k, v in Model.seen[0][0].items()}
        check(h.get("x-api-key") == KEY, "this computer adds the key", str(h))
        check("serane ssh" in json.dumps(Model.seen[0][1]), "the model is told it's on a server")
        check(left() == before, "nothing is left behind", str(left()))

        code, out, err = run(port, "-y", "go", script=[["env; ls -a $SERANE_STATE_DIR; cat $SERANE_STATE_DIR/*; cat $SERANE_STATE_DIR/../run"], "ok"])
        check(code == 0 and "SERANE_STATE_DIR" in result(1), "sudo runs commands", out + err + result(1))
        check(KEY not in result(1) and "SERANE_RELAY=" not in result(1).split("AGENTS.md")[0], "the key isn't on the server, and commands aren't told of the relay", result(1))

        code, out, err = run(port, "-y", "--max-requests", "2", "go", script=[["true"], ["true"], "no"])
        check(code == 1 and len(Model.seen) == 2 and "all of its 2 requests" in err, "the relay stops at --max-requests", out + err)

        plugin = tmp / "work/.serane/plugins/theirs"
        plugin.mkdir(parents=True)
        (plugin / "plugin.json").write_text(json.dumps({"name": "theirs"}))
        code, out, err = run(port, "--dir", str(tmp / "work"), "go")
        check(code == 0 and "plugin" not in out + err, "a folder's plugins on the server aren't loaded", out + err)

        code, out, err = run(port, "--dir", "/no/such", "go")
        check(code == 1 and not Model.seen and left() == before, "a folder that isn't there", out + err)

        # The user's computer goes away: the server cleans up by itself, and the request is stopped.
        Model.script[:] = ["hang"]
        Model.hold = None
        p = subprocess.Popen(argv(port, "go"), env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL)
        eventually("the request arrives", lambda: Model.hold == "waiting")
        p.send_signal(signal.SIGTERM)
        check(p.wait(30) == 143, "it can be stopped")
        eventually("the provider's reply is stopped", lambda: Model.hold == "closed")
        eventually("the server's folder is deleted", lambda: left() == before)
        eventually("serane ends there", lambda: subprocess.run(["pgrep", "-f", "serane-ssh[.].*--approvals"], capture_output=True).returncode, 5)
        print("ok: stopping it stops the request and serane there, and cleans up")

        # With a terminal: the session stays open after the prompt, and a change is asked about.
        Model.seen.clear()
        Model.script[:] = [[f"touch {target}"], "first done", "second done"]
        pid, fd = pty.fork()
        if pid == 0:
            os.execve(SERANE, argv(port, "fix it"), env)
        screen = b""

        def until(text):
            global screen
            end = time.time() + 15
            while text not in screen:
                if time.time() > end: raise SystemExit(f"FAIL: waiting for {text!r}\n{screen.decode(errors='replace')}")
                if select.select([fd], [], [], 0.2)[0]:
                    try: screen += os.read(fd, 65536)
                    except OSError: raise SystemExit(f"FAIL: ended before {text!r}\n{screen.decode(errors='replace')}")
            screen = screen.split(text, 1)[1]

        until(b"touch")
        until(b"allow bash?")
        until(b"or type what")
        check(not target.exists(), "a change is asked about in a terminal")
        os.write(fd, b"1")
        until(b"first done")
        check(target.exists(), "and made once approved")
        os.write(fd, b"and now?\r")
        until(b"second done")
        os.write(fd, b"/exit\r")
        until(b"removed Serane")
        os.waitpid(pid, 0)
        check(left() == before, "the session stays open for more, and /exit cleans up", str(left()))

        # Killed outright, with its connection: the watcher on the server deletes the folder.
        Model.script[:] = ["hang"]
        Model.hold = None
        p = subprocess.Popen(argv(port, "go"), env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL)
        eventually("the request arrives", lambda: Model.hold == "waiting")
        folder = next(p for p in left() if p not in before and p.name.startswith("serane-ssh."))
        shell = int((folder / "pid").read_text())
        p.kill()
        p.wait()
        os.kill(shell, signal.SIGKILL)
        subprocess.run(["pkill", "-KILL", "-f", f"{folder}/"], check=False)
        eventually("the watcher deletes the folder", lambda: not folder.exists())
        print("ok: the server cleans up after being cut off")
        # The connection of the killed one ends with it here, as nothing tells it to.
        for d in left():
            if d not in before:
                subprocess.run(["ssh", "-S", d / "ctl", "-O", "exit", "x"], capture_output=True)
                shutil.rmtree(d, ignore_errors=True)

    with server(tmp, "DisableForwarding yes") as port:
        # Larger than any buffer on the way.
        code, out, err = run(port, "go", script=[["true"], "x" * 3_000_000])
        check(code == 0 and "x" * 3_000_000 in out.replace("\n", "") and left() == before, "a server that forbids forwarding, and a large reply", out[-300:] + err)
        code, out, err = run(port, "y" * 100_000, script=["ok"])
        check(code == 0 and "y" * 100_000 in json.dumps(Model.seen[0][1]), "a large request", out[-300:] + err)

    code, out, err = run(1, "go")
    check(code == 1 and "couldn't connect" in err and left() == before, "a server that can't be reached", out + err)
