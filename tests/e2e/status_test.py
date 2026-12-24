"""What pikachu tells the terminal about itself (OSC 7501 and OSC 7577), in both interfaces, in a terminal that says it is
Rex. argv: pikachu binary, and --pixel if it has the pixel interface."""
import base64, hashlib, json, os, re, signal, sys, tempfile

from pixel_test import PIKACHU, Api, Terminal, check, until

TOKEN = "test-token-0123456789abcdef"
REX = {"TERM_PROGRAM": "rex", "REX_BLOCK": "block-1", "OSC7577_TOKEN": TOKEN}


def rex(api):
    return {**REX, "ANTHROPIC_API_KEY": "test", "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{api.server.server_port}"}


def pairs(body):
    return dict(p.split("=", 1) for p in body.split(":"))


def statuses(t):
    """[state, kind, message] of each report."""
    out = []
    for m in re.finditer(rb"\x1b\]7501;([^\x1b]*)\x1b\\", t.raw):
        p = pairs(m[1].decode())
        out.append([p["state"], p.get("kind", ""), base64.b64decode(p.get("msg", "")).decode()])
    return out


def resumes(t):
    """The command and folder of each report, or None for one that takes it back."""
    out = []
    for m in re.finditer(rb"\x1b\]7577;([^\x1b]*)\x1b\\", t.raw):
        body, mac = m[1].decode().rsplit(":mac=", 1)
        if hashlib.sha256(f"{body}:{TOKEN}".encode()).hexdigest() != mac:
            raise SystemExit("FAIL: a resume report with a wrong hash")
        p = pairs(body)
        if p["pid"] != str(t.pid):
            raise SystemExit("FAIL: a resume report for another process")
        dec = lambda s: base64.b64decode(s).decode()
        out.append(None if "clear" in p else ([dec(a) for a in p["argv"].split(",")], dec(p["cwd"])))
    return out


def session(tmp, plain):
    what = "text" if plain else "pixel"
    ws, home = os.path.join(tmp, what, "ws"), os.path.join(tmp, what, "home")
    os.makedirs(ws), os.makedirs(home)
    ws = os.path.realpath(ws)
    api = Api([[["bash", {"command": "echo \"[$OSC7577_TOKEN]\" > made; echo $REX_BLOCK >> made"}]], "# Made it.\nAnd more."])
    ready = (lambda t: b"\xe2\x80\xba" in t.raw) if plain else (lambda t: t.alt and t.images > 0)

    t = Terminal(api, ws, home, plain=plain, env=rex(api), args=("--no-wake",))
    until(lambda: ready(t) and statuses(t), f"the {what} interface", pump=t.pump)
    check(statuses(t) == [["idle", "", ""]] and not resumes(t), f"{what}: idle, with nothing to resume yet", str(statuses(t)))
    t.send("make a file\r")
    until(lambda: any(s[0] == "blocked" for s in statuses(t)), "the approval", pump=t.pump)
    s = statuses(t)
    check(s[1][0] == "working" and s[-1][1] == "permission" and s[-1][2].startswith("Allow bash echo"),
          f"{what}: working, then blocked on an approval", str(s))
    check(len(resumes(t)) == 1, f"{what}: how to resume is known during the first turn", str(resumes(t)))
    t.pump(1.0)
    t.send("y" if plain else "y\r")
    until(lambda: statuses(t)[-1][0] == "done", "the end of the turn", pump=t.pump)
    check(statuses(t)[-2][0] == "working" and statuses(t)[-1][2] == "Made it.", f"{what}: done, with the reply", str(statuses(t)))
    with open(os.path.join(ws, "made")) as f:
        check(f.read() == "[]\nblock-1\n", f"{what}: commands don't get the token, but know their pane")
    argv, cwd = resumes(t)[0]
    check(argv[:2] == [PIKACHU, "--session"] and argv[3:] == ["--approvals", "ask"] and cwd == ws,
          f"{what}: the resume command", str(argv))

    # The terminal goes away: what it knows has to stay.
    os.kill(t.pid, signal.SIGHUP)
    until(t.exited, "pikachu to end", pump=t.pump)
    check(None not in resumes(t), f"{what}: a terminal that closes keeps the resume command", str(resumes(t)))

    # As the terminal would after a restart, except that the user has yolo on this time.
    t = Terminal(api, cwd, home, plain=plain, env=rex(api), args=(*argv[1:3], "--yolo"))
    until(lambda: ready(t) and resumes(t), "the resumed session", pump=t.pump)
    check(resumes(t)[0][0] == [*argv[:3], "--approvals", "auto"], f"{what}: resumed, and yolo isn't reported", str(resumes(t)))
    t.send("and again\r")
    until(lambda: any(s[0] == "done" for s in statuses(t)), "the next turn", pump=t.pump)
    check("make a file" in json.dumps(api.bodies[-1]["messages"]), f"{what}: it has the conversation")
    t.pump(0.3)
    t.send("/clear\r")
    until(lambda: resumes(t)[-1] is None, "/clear", pump=t.pump)
    t.send("start over\r")
    until(lambda: resumes(t)[-1] is not None, "the new conversation", pump=t.pump)
    check(resumes(t)[-1][0][2] != argv[2], f"{what}: after /clear, the new conversation is reported")
    until(lambda: statuses(t)[-1][0] == "done", "its turn", pump=t.pump)
    t.pump(0.3)
    t.send("/exit\r")
    until(t.exited, "pikachu to exit", pump=t.pump)
    t.pump(0.3)
    check(resumes(t)[-1] is None and statuses(t)[-1][0] == "clear", f"{what}: quitting takes everything back", str(statuses(t)[-2:]))
    check(TOKEN.encode() not in t.raw, f"{what}: the token is never sent")

    t = Terminal(api, ws, home, plain=plain)
    until(lambda: ready(t), "another terminal", pump=t.pump)
    t.send("hello\r")
    n = len(api.bodies)
    until(lambda: len(api.bodies) > n or b"Made it" in t.raw, "a reply", pump=t.pump)
    t.pump(0.3)
    check(not statuses(t) and not resumes(t), f"{what}: another terminal is told nothing")
    os.kill(t.pid, signal.SIGKILL), os.waitpid(t.pid, 0)


def one_shot(tmp):
    ws, home = os.path.join(tmp, "one", "ws"), os.path.join(tmp, "one", "home")
    os.makedirs(ws), os.makedirs(home)
    api = Api(["Hi."])
    t = Terminal(api, ws, home, plain=True, env=rex(api), args=("say hi",))
    until(t.exited, "the single prompt", pump=t.pump)
    t.pump(0.3)
    check([s[0] for s in statuses(t)] == ["working", "done"] and not resumes(t),
          "a single prompt leaves that it is done, and nothing to resume", str(statuses(t)))


with tempfile.TemporaryDirectory() as tmp:
    session(tmp, plain=True)
    if "--pixel" in sys.argv:
        session(tmp, plain=False)
    one_shot(tmp)
