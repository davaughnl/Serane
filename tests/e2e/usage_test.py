"""/usage says what this session cost where the price is known; `serane usage` totals saved requests by day and model."""
import json, os, subprocess, sys, tempfile, time

from terminal_test import SERANE, Api, check

tmp = tempfile.mkdtemp()
home, ws = os.path.join(tmp, "home"), os.path.join(tmp, "ws")
os.mkdir(home), os.mkdir(ws)
api = Api(["REPLY"])
env = {"PATH": "/usr/bin:/bin", "HOME": home, "ANTHROPIC_API_KEY": "test",
       "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{api.server.server_port}"}


def run(*args, stdin="", **more):
    p = subprocess.run([SERANE, *args], cwd=ws, env={**env, **more}, input=stdin, capture_output=True, text=True, timeout=30)
    return p.returncode, p.stdout + p.stderr


code, out = run("usage")
check(code == 0 and "no usage logged yet" in out, "nothing yet", out)

code, out = run("--no-mcp", "--model", "claude-sonnet-4-6", stdin="hi\n/usage\n")
check("output 1 " in out and "cost <$0.001" in out, "/usage has the cost", out)
code, out = run("--no-mcp", "--model", "mystery-model", stdin="hi\n/usage\n")
check("cost unknown" in out, "and says when it isn't known", out)

# An earlier day, so that days are kept apart.
log = os.path.join(home, ".serane", "usage.jsonl")
old = time.mktime((2020, 3, 5, 12, 0, 0, 0, 0, -1))
with open(log, "a") as f:
    for cost in (1.25, 2.0):
        f.write(json.dumps({"time": old, "provider": "anthropic", "model": "m", "input": 1000, "output": 5,
                            "cache_read": 0, "cache_write": 0, "cost_usd": cost}) + "\n")
    f.write(json.dumps({"time": old, "provider": "chatgpt", "model": "g", "input": 7, "output": 1,
                        "cache_read": 0, "cache_write": 0, "cost_usd": 9.0}) + "\n")
    f.write("half a li")

code, out = run("usage")
lines = out.splitlines()
check(code == 0 and any(l.startswith("2020-03-05  anthropic/m ") and "input 2.0k" in l and "output 10 " in l and
                        l.endswith("cost $3.25") for l in lines), "totals per day and model", out)
check(any("mystery-model" in l and l.endswith("cost unknown") for l in lines), "unknown price is said", out)
check(any("chatgpt/g" in l and "ChatGPT plan" in l for l in lines), "a plan isn't priced", out)
check("total cost $3.25, not counting 1 request(s) of unknown price" in out, "total", out)

code, out = run("usage", SERANE_USAGE_LOG="off")
check("usage log is off" in out, "says when there is no log", out)
