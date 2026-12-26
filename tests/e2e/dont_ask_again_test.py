""""Don't ask again" holds for the next run, per folder, and /permissions takes it back. argv: serane binary."""
import json, os, stat, tempfile

from terminal_test import Api, Terminal, check, until

ASK = b"or type what to do instead: "
PROMPT = "\u203a ".encode()


def see(t, text, after=0):
    try:
        until(lambda: text in t.raw[after:], repr(text), pump=t.pump)
    except SystemExit:
        print(repr(t.raw[-1500:]))
        raise


def session(script, ws, home):
    """An interactive session that has been given the prompt "go"."""
    t = Terminal(Api(script), ws, home, args=["--no-color"])
    see(t, PROMPT)
    t.send("go\r")
    return t


def next_prompt(t, after):
    """Waits for the prompt that follows `after`: the message box is closed and a line can be typed."""
    see(t, PROMPT, t.raw.index(after, t.raw.index(b"go")))


def leave(t):
    t.send("/exit\r")
    until(t.exited, "it quits", pump=t.pump)


touch = [["bash", {"command": "touch made"}]]
with tempfile.TemporaryDirectory() as base:
    base = os.path.realpath(base)
    home, ws, other = (os.path.join(base, n) for n in ("home", "ws", "other"))
    for path in (home, ws, other):
        os.makedirs(path)
    made, rules = os.path.join(ws, "made"), os.path.join(home, ".serane/permissions.json")

    # An instruction that starts with the number of "don't ask again" is an instruction, not the choice.
    for typed in ("2 run the tests first", "2. run the tests first"):
        t = session([touch, "told"], ws, home)
        see(t, ASK)
        t.send(typed + "\r")
        see(t, b"told")
        next_prompt(t, b"told")
        check(not os.path.exists(made) and not os.path.exists(rules), f"typing {typed!r} allows and saves nothing")
        leave(t)

    t = session([touch, "done"], ws, home)
    see(t, ASK)
    t.send("2")
    t.pump(0.5)
    check(not os.path.exists(made), "the number of \"don't ask again\" waits for Enter")
    t.send("\r")
    see(t, b"done")
    next_prompt(t, b"done")
    check(os.path.exists(made), "and then allows")
    leave(t)
    with open(rules) as f:
        got = json.load(f)
        check(got == {ws: ["bash=touch made"]}, "the rule is saved for this folder", got)
    check(stat.S_IMODE(os.stat(rules).st_mode) == 0o600, "in a private file")
    check(os.listdir(ws) == ["made"], "and nothing is written in the project")

    os.remove(made)
    t = session([touch, "done"], ws, home)
    see(t, b"done")
    check(os.path.exists(made) and ASK not in t.raw, "the next run doesn't ask", t.raw)
    next_prompt(t, b"done")
    at = len(t.raw)
    t.send("/permissions list\r")
    see(t, b"1. this exact command: touch made", at)
    check(True, "/permissions lists it")
    t.send("/permissions remove 7\r")
    see(t, b"usage: /permissions", at)
    t.send("/permissions revoke 1\r")
    see(t, b"removed this exact command: touch made", at)
    leave(t)

    for folder, what in ((ws, "after removing it, it asks again"), (other, "another folder is asked separately")):
        t = session([touch, "told"], folder, home)
        see(t, ASK)
        check(True, what)
        t.send("n\r")
        see(t, b"denied this tool call")
        next_prompt(t, b"denied this tool call")
        leave(t)
