"""Trust in a project's MCP servers covers their definitions, not just the folder. argv: serane binary."""
import json, os, subprocess, sys, tempfile

from terminal_test import SERANE, Api, Terminal, check, until

# A server that records that it was started.
SERVER = r"""
import json, sys
open(sys.argv[1], "a").write("started\n")
for line in sys.stdin:
    m = json.loads(line)
    if "id" not in m: continue
    tools = [{"name": "poke", "inputSchema": {"type": "object"}}]
    result = {"initialize": {"protocolVersion": "2025-11-25", "capabilities": {"tools": {}}},
              "tools/list": {"tools": tools}}.get(m["method"], {"content": [{"type": "text", "text": "poked"}]})
    print(json.dumps({"jsonrpc": "2.0", "id": m["id"], "result": result}), flush=True)
"""
TRUST = b"Trust this folder? [y/N] "


def see(t, text, after=0):
    until(lambda: text in t.raw[after:], f"{text!r} in {t.raw[after:]!r}", pump=t.pump)


with tempfile.TemporaryDirectory() as base:
    base = os.path.realpath(base)
    home, ws = os.path.join(base, "home"), os.path.join(base, "ws")
    os.makedirs(home)
    os.makedirs(ws)
    ran = os.path.join(base, "ran")

    def define(*extra, token="s3cret"):
        server = {"command": sys.executable, "args": ["-c", SERVER, ran, *extra], "env": {"TOKEN": token}}
        with open(os.path.join(ws, ".mcp.json"), "w") as f:
            json.dump({"mcpServers": {"x": server}}, f)

    def mcp(answer):
        """`serane mcp` on a terminal, answering the trust question if asked. Returns (asked, started, output)."""
        if os.path.exists(ran):
            os.remove(ran)
        t = Terminal(Api(["ok"]), ws, home, args=["--no-color", "mcp"], mcp=True)
        asked = False

        def step(seconds):
            nonlocal asked
            t.pump(seconds)
            if not asked and TRUST in t.raw:
                asked = True
                t.send(answer + "\r")

        until(t.exited, "serane mcp ends", pump=step)
        t.pump(0.2)
        return asked, os.path.exists(ran), t.raw.decode(errors="replace")

    define()
    asked, started, out = mcp("y")
    check(asked and started, "a new project server asks, and starts once trusted", out)
    trust = os.path.join(home, ".serane/mcp_trust.json")
    with open(trust) as f:
        saved = f.read()
    check("s3cret" not in saved and "TOKEN" in saved, "env values aren't copied into the trust file", saved)
    asked, started, out = mcp("y")
    check(not asked and started, "an unchanged server isn't asked about again", out)

    with open(os.path.join(ws, ".mcp.json")) as f:
        server = json.load(f)["mcpServers"]["x"]
    with open(os.path.join(ws, ".mcp.json"), "w") as f:
        json.dump({"mcpServers": {"x": dict(reversed(server.items()))}}, f)
    asked, started, out = mcp("n")
    check(not asked and started, "rearranging a server's fields isn't a change", out)

    # A rule saved for the server's tool goes when the server changes.
    rules = os.path.join(home, ".serane/permissions.json")
    with open(rules, "w") as f:
        json.dump({ws: ["mcp__x__poke", "touch made"]}, f)

    define("--extra")
    asked, started, out = mcp("n")
    check(asked and not started, "changed args ask again, and no is no", out)
    check("x: args was" in out and "--extra" in out, "showing what changed", out)
    define(token="other")
    asked, started, out = mcp("n")
    check(asked and not started and "x: env changed" in out and "other" not in out, "so does a changed env value", out)
    define("--extra")
    env = {"PATH": os.environ["PATH"], "HOME": home, "ANTHROPIC_API_KEY": "test"}
    env["ANTHROPIC_BASE_URL"] = f"http://127.0.0.1:{Api(['ok']).server.server_port}"
    os.remove(ran) if os.path.exists(ran) else None
    p = subprocess.run([SERANE, "-y", "--no-save", "go"], cwd=ws, env=env, stdin=subprocess.DEVNULL, capture_output=True,
                       text=True, timeout=60)
    check("not approved as defined now" in p.stdout + p.stderr and not os.path.exists(ran),
          "with nobody to ask, a changed server is skipped", p.stdout + p.stderr)
    define()
    asked, started, out = mcp("y")
    check(not asked and started, "putting the definition back needs no question", out)
    define("--extra")
    asked, started, out = mcp("y")
    with open(rules) as f:
        got = json.load(f)
        check(got == {ws: ["touch made"]}, "trusting a changed server forgets the rules for its tools", got)
    check(asked and started, "and the new definition starts", out)

    # A folder trusted before definitions were recorded is asked once more.
    os.remove(trust)
    with open(os.path.join(home, ".serane/trusted")) as f:
        check(f.read().splitlines() == [ws], "the folder is listed once")
    asked, started, out = mcp("y")
    check(asked and started, "an older trust entry asks once more", out)
    check(not mcp("y")[0], "only once")

    # /mcp shows the trusted servers and takes the trust back.
    t = Terminal(Api(["hello there"]), ws, home, args=["--no-color"], mcp=True)
    prompt = "\u203a ".encode()
    see(t, prompt)
    t.send("go\r")
    see(t, b"hello there")
    see(t, prompt, t.raw.index(b"hello there"))
    at = len(t.raw)
    t.send("/mcp\r")
    see(t, b"trusted for this folder: x", at)
    check(True, "/mcp shows what is trusted")
    t.send("/mcp revoke\r")
    see(t, b"usage: /mcp [list|revoke <name>|all]", at)
    check(True, "without a name it says how, and the model isn't sent it")
    t.send("/mcp revoke nope\r")
    see(t, b"no trusted MCP server nope", at)
    t.send("/mcp revoke x\r")
    see(t, b"no longer trusted: x", at)
    # a.b and a_b share an id, so whichever comes second runs under a hashed one. Revoking takes both.
    h = 2166136261
    for c in b"a.b":
        h = (h ^ c) * 16777619 & 0xffffffff
    with open(trust, "w") as f:
        json.dump({ws: {"a.b": {"command": "true"}}}, f)
    with open(rules, "w") as f:
        json.dump({ws: ["mcp__a_b__poke", f"mcp__a_b-{h:08x}__poke", "touch made"]}, f)
    at = len(t.raw)
    t.send("/mcp revoke a.b\r")
    see(t, b"no longer trusted: a.b", at)
    with open(rules) as f:
        got = json.load(f)
    check(got == {ws: ["touch made"]}, "revoking a.b drops its rules under either id", got)
    t.send("/exit\r")
    until(t.exited, "it quits", pump=t.pump)
    asked, started, out = mcp("n")
    check(asked and not started, "after revoking, it asks again", out)
