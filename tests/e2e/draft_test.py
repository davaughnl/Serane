"""Draft recovery: what is typed and not sent survives a kill, per folder, and is never sent by itself."""
import os, signal, stat, subprocess, sys, tempfile, time

from terminal_test import SERANE, Api, Terminal, check, until


def main():
    tmp = tempfile.mkdtemp()
    home, ws, other = (os.path.join(tmp, n) for n in ("home", "ws", "other"))
    for d in (home, ws, other):
        os.mkdir(d)
    drafts = os.path.join(home, ".serane", "drafts")
    api = Api(["REPLY ONE", [["bash", {"command": "sleep 30"}]], "REPLY"])

    def start(where=ws, args=()):
        t = Terminal(api, where, home, args)
        until(lambda: "›".encode() in t.raw, "the prompt", pump=t.pump)
        return t

    def saved():
        found = [f for f in os.listdir(drafts) if "." not in f] if os.path.isdir(drafts) else []  # not one half written
        try:
            return "".join(open(os.path.join(drafts, f)).read() for f in found)
        except FileNotFoundError:  # removed since it was listed
            return ""

    def kill(t):
        os.kill(t.pid, signal.SIGKILL)
        os.waitpid(t.pid, 0)

    # The idle prompt: typed, edited, never entered.
    t = start()
    t.send("half a thoughX\x7ft é")
    until(lambda: saved() == "half a thought é", "the draft on disk", pump=t.pump)
    name = os.listdir(drafts)[0]
    check(stat.S_IMODE(os.stat(os.path.join(drafts, name)).st_mode) == 0o600, "only the user can read it")
    check(stat.S_IMODE(os.stat(drafts).st_mode) == 0o700, "or list the folder")
    kill(t)

    t = start(other)
    t.pump(0.5)
    check(b"half a thought" not in t.raw, "another folder doesn't get it", t.raw)
    kill(t)

    t = start()
    until(lambda: "half a thought é".encode() in t.raw, "the draft back", pump=t.pump)
    t.pump(0.5)
    check(not api.bodies, "a restored draft isn't sent by itself")
    t.send(" finished\r")
    until(lambda: b"REPLY ONE" in t.raw, "the reply", pump=t.pump)
    check("half a thought é finished" in str(api.bodies[0]["messages"]), "it is sent with Enter", api.bodies[0])
    until(lambda: not saved(), "nothing left once sent", pump=t.pump)

    # While a turn runs: one message queued, another half typed.
    mark = len(t.raw)
    t.send("go\r")
    # This turn's box, not the last one's: its command is shown once it runs.
    until(lambda: b"sleep 30" in t.raw[mark:] and b"type to queue" in t.raw[mark:], "the message box", pump=t.pump)
    time.sleep(0.2)
    t.send("queued one\rhalf two")
    until(lambda: saved() == "queued one\nhalf two", "both on disk", pump=t.pump)
    kill(t)

    before = len(api.bodies)
    t = start()
    until(lambda: b"queued one" in t.raw and b"half two" in t.raw, "both back in the input", pump=t.pump)
    t.pump(0.5)
    check(len(api.bodies) == before, "and not sent")
    mark = len(t.raw)
    t.send("\x03")
    until(lambda: not saved(), "Ctrl-C drops it", pump=t.pump)
    # Not before the next prompt reads keys: until then the terminal itself would take the Ctrl-D.
    until(lambda: b"\x1b[?2004h" in t.raw[mark:], "the next prompt", pump=t.pump)
    t.send("\x04")
    until(t.exited, "Ctrl-D leaves", pump=t.pump)

    t = start(args=("--no-save",))
    t.send("secret plan")
    t.pump(0.6)
    check(not saved(), "--no-save keeps no draft")
    kill(t)
    # A redraw shows what was typed, not "~" for the home folder, and leaves the lines above it alone.
    t = start()
    t.send(f"ls {home}/xy")
    until(lambda: saved() == f"ls {home}/xy", "the path typed", pump=t.pump)
    mark = len(t.raw)
    t.send("\x7f")
    until(lambda: f"ls {home}/x".encode() in t.raw[mark:], "the path as typed after Backspace", pump=t.pump)
    t.send("\x15")
    # Editing the end of a long paste draws only its last line again: the first may have scrolled away.
    lines = "\n".join(f"row {i:02}" for i in range(50))
    t.send(f"\x1b[200~{lines}\x1b[201~")
    until(lambda: saved() == lines, "the paste", pump=t.pump)
    t.send("\x7f\x7f")
    until(lambda: saved() == lines[:-2], "two characters erased", pump=t.pump)
    t.pump(0.3)
    check(t.raw.count(b"row 00") == 1 and b"row 4" in t.raw, "the paste isn't printed again", t.raw[-300:])
    kill(t)

    # A run that can't show the draft, such as one with piped input, leaves it for one that can.
    t = start()
    until(lambda: b"row 48" in t.raw, "it is back", pump=t.pump)
    kill(t)
    env = {"PATH": "/usr/bin:/bin", "HOME": home, "ANTHROPIC_API_KEY": "test",
           "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{api.server.server_port}"}
    subprocess.run([SERANE, "--no-mcp"], cwd=ws, env=env, input="one\ntwo\n", capture_output=True, text=True, timeout=30)
    check(saved() == lines[:-2], "a piped run doesn't take or remove it", saved())
    print("all draft tests passed")


main()
