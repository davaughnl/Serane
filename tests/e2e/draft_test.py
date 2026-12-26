"""Draft recovery: what is typed and not sent survives a kill, per folder, and is never sent by itself."""
import os, signal, stat, sys, tempfile, time

from terminal_test import Api, Terminal, check, until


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
        return "".join(open(os.path.join(drafts, f)).read() for f in found)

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
    t.send("go\r")
    until(lambda: b"type to queue" in t.raw, "the message box", pump=t.pump)
    time.sleep(0.2)
    t.send("queued one\rhalf two")
    until(lambda: saved() == "queued one\nhalf two", "both on disk", pump=t.pump)
    kill(t)

    before = len(api.bodies)
    t = start()
    until(lambda: b"queued one" in t.raw and b"half two" in t.raw, "both back in the input", pump=t.pump)
    t.pump(0.5)
    check(len(api.bodies) == before, "and not sent")
    t.send("\x03")
    until(lambda: not saved(), "Ctrl-C drops it", pump=t.pump)
    t.send("\x04")
    until(t.exited, "Ctrl-D leaves", pump=t.pump)

    t = start(args=("--no-save",))
    t.send("secret plan")
    t.pump(0.6)
    check(not saved(), "--no-save keeps no draft")
    kill(t)
    print("all draft tests passed")


main()
