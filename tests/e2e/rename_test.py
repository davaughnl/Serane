"""/rename and `serane rename`: the title shown by -r, /history and `serane sessions`; a fork keeps its own."""
import os, subprocess, sys, tempfile

from terminal_test import SERANE, Api, check

tmp = tempfile.mkdtemp()
home, ws = os.path.join(tmp, "home"), os.path.join(tmp, "ws")
os.mkdir(home), os.mkdir(ws)
api = Api(["REPLY"])
env = {"PATH": "/usr/bin:/bin", "HOME": home, "ANTHROPIC_API_KEY": "test",
       "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{api.server.server_port}"}


def run(*args, stdin=""):
    p = subprocess.run([SERANE, *args], cwd=ws, env=env, input=stdin, capture_output=True, text=True, timeout=30)
    return p.returncode, p.stdout + p.stderr


def ids():
    return [f[:-6] for f in sorted(os.listdir(os.path.join(home, ".serane", "sessions"))) if f.endswith(".jsonl")]


code, out = run("--no-mcp", stdin="first prompt\n/rename Parser work\n/history\n")
check(code == 0 and "renamed" in out and "Parser work" in out.split("renamed")[1], "/rename shows in /history", out)
[original] = ids()

code, out = run("sessions")
check("Parser work" in out and "first prompt" not in out, "and in serane sessions", out)

code, out = run("--no-mcp", "--session", original, stdin="/show\n")
check("Parser work" in out, "and when continued", out)

code, out = run("--no-mcp", "--session", original, "--fork", stdin="second\n")
[fork] = [i for i in ids() if i != original]
code, out = run("rename", fork, "The", "copy's", "title")
check(code == 0, "serane rename <id> <title>", out)
code, out = run("sessions")
check("Parser work" in out and "The copy's title" in out, "a fork keeps its own title", out)

code, out = run("rename", original, "New name")
code, out = run("sessions")
check("New name" in out and "The copy's title" in out and "Parser work" not in out, "renaming one leaves the other", out)

code, out = run("rename", "nope", "x")
check(code == 1 and "there is no session nope" in out, "an unknown id is refused", out)
code, out = run("rename", "../../etc", "x")
check(code == 1 and "there is no session" in out, "and so is a path", out)
code, out = run("rename", original)
check(code == 1 and "serane rename <id> <title>" in out, "a title is needed", out)
