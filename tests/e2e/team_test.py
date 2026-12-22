"""Team mode: the orchestrator runs child agents in parallel through the `task` tool, within their limits."""
import json
import os
import pathlib
import subprocess
import tempfile
import threading
import time
from contextlib import ExitStack

import cli_test as fixture

check = fixture.check


def results(body):
    return [b for m in body["messages"] if m["role"] == "user" and isinstance(m["content"], list)
            for b in m["content"] if b.get("type") == "tool_result"]


def first_prompt(body):
    content = body["messages"][0]["content"]
    return content if isinstance(content, str) else json.dumps(content)


def tool_names(body):
    return [t["name"] for t in body.get("tools", [])]


class Script:
    """Answers the orchestrator and each child by what the request is, since children run at the same time."""

    def __init__(self, tasks, children):
        self.tasks, self.children = tasks, children
        self.lock = threading.Lock()
        self.child_bodies, self.orchestrator_bodies, self.started = {}, [], {}

    def __call__(self, body):
        if "task" in tool_names(body):
            self.orchestrator_bodies.append(body)
            return [["task", self.tasks]] if not results(body) else "all reviewed"
        prompt = first_prompt(body)
        task = next(t for t in self.children if f"Your task ({t}" in prompt)
        with self.lock:
            self.child_bodies.setdefault(task, []).append(body)
            self.started.setdefault(task, time.time())
        steps = self.children[task]
        step = steps[min(len(results(body)), len(steps) - 1)]
        if isinstance(step, tuple):  # (seconds to wait, reply)
            time.sleep(step[0])
            step = step[1]
        return step


def run(script, *args, env=None, undo=False):
    api = fixture.Api([script])
    p = subprocess.run([fixture.AX, "--no-save", *([] if undo else ["--no-undo"]), "--no-instructions", *args, "build it"], cwd=fixture.ws,
                       env={**api.env, **(env or {})}, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=60)
    # The exit code tells a crash (negative) from a turn that failed.
    return p.returncode, p.stdout + p.stderr + (f"\n[exit code {p.returncode}]" if p.returncode else ""), api


def write_team(text, where=None):
    path = pathlib.Path(where or pathlib.Path(fixture.work, "home", ".pikachu"), "team.json")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(text))


def test_off_by_default():
    write_team({"roles": {"reviewer": {"description": "Reviews."}}})
    code, out, api = run(lambda body: "hello", "-y")
    check(code == 0 and "task" not in tool_names(api.bodies[0]), "without --team there is no task tool", out)
    code, out, api = run(lambda body: "hello", "-y", env={"PIKACHU_TEAM": "on"})
    check(code == 0 and "task" in tool_names(api.bodies[0]), "PIKACHU_TEAM=on offers it", out)
    code, out, api = run(lambda body: "hello", "-y", "--no-team", env={"PIKACHU_TEAM": "on"})
    check(code == 0 and "task" not in tool_names(api.bodies[0]), "--no-team wins over PIKACHU_TEAM", out)


def test_parallel_group():
    write_team({"maxParallel": 4, "roles": {"reviewer": {"description": "Reviews finished work.", "tools": ["read_file"],
                                                         "instructions": "Be strict about edge cases."}}})
    pathlib.Path(fixture.ws, "shared.txt").write_text("contract")
    script = Script(
        {"action": "run", "title": "two files", "contract": "each file holds its own letter",
         "tasks": [{"id": "alpha", "role": "worker", "prompt": "write a.txt", "files": ["a.txt"]},
                   {"id": "beta", "role": "worker", "prompt": "write b.txt", "files": ["out/"]},
                   {"id": "gamma", "role": "reviewer", "prompt": "read shared.txt"}]},
        {"alpha": [(1.0, [["write_file", {"path": "a.txt", "content": "A"}]]), "alpha wrote a.txt"],
         "beta": [(1.0, [["write_file", {"path": "out/b.txt", "content": "B"}],
                         ["write_file", {"path": "a.txt", "content": "stolen"}],
                         ["bash", {"command": "make"}]]), "beta wrote out/b.txt"],
         "gamma": [[["read_file", {"path": "shared.txt"}], ["write_file", {"path": "x.txt", "content": "x"}]], "looks fine"]})
    usage = pathlib.Path(fixture.work, "usage.jsonl")
    t0 = time.time()
    code, out, api = run(script, "-y", "--team", env={"PIKACHU_USAGE_LOG": str(usage)})
    check(code == 0, "the turn finishes", out)
    check(pathlib.Path(fixture.ws, "a.txt").read_text() == "A" and pathlib.Path(fixture.ws, "out/b.txt").read_text() == "B",
          "each child wrote its own file", out)
    check(not pathlib.Path(fixture.ws, "x.txt").exists(), "a read-only role can't write")
    starts = sorted(script.started.values())
    check(starts[-1] - starts[0] < 0.9 and time.time() - t0 < 10, "children start together, not one after another")

    report = [r for r in results(api.bodies[-1]) if "Task group" in json.dumps(r)]
    text = json.dumps(report)
    check(report and "3 of 3 finished" in text, "the orchestrator gets one result for the group", text)
    check("alpha wrote a.txt" in text and "beta wrote out/b.txt" in text and "looks fine" in text, "with every report", text)

    alpha = script.child_bodies["alpha"][0]
    prompt = first_prompt(alpha)
    check("each file holds its own letter" in prompt and "a.txt" in prompt, "children get the contract and their files")
    check("build it" not in json.dumps(alpha["messages"]), "children don't see the orchestrator's conversation")
    check(set(tool_names(alpha)) == {"read_file", "write_file", "edit_file", "apply_patch", "bash", "exec"}, "workers get the worker tools only",
          str(tool_names(alpha)))
    gamma = script.child_bodies["gamma"][0]
    check(tool_names(gamma) == ["read_file"], "a custom role gets only its tools", str(tool_names(gamma)))
    check("Be strict about edge cases." in first_prompt(gamma), "and its instructions")

    beta_results = json.dumps(results(script.child_bodies["beta"][-1]))
    check("may only change the files it was given" in beta_results, "a write outside the task's files is refused", beta_results)
    check("may only read" in beta_results, "shell commands that write are refused, even with -y", beta_results)
    gamma_results = json.dumps(results(script.child_bodies["gamma"][-1]))
    check("can't use write_file" in gamma_results and "contract" in gamma_results, "the reviewer read but couldn't write")

    roles = [json.loads(line).get("role") for line in usage.read_text().splitlines()]
    check(roles.count("worker") >= 4 and roles.count("reviewer") >= 2 and None in roles,
          "usage records say which role made each request", str(roles))


def test_rejected_before_start():
    write_team({})
    script = Script({"action": "run", "tasks": [{"id": "a", "role": "worker", "prompt": "p", "files": ["same.txt"]},
                                                {"id": "b", "role": "worker", "prompt": "q", "files": ["same.txt"]}]}, {})
    code, out, api = run(script, "-y", "--team")
    text = json.dumps(results(api.bodies[-1]))
    check(code == 0 and "would both change" in text and not script.child_bodies, "overlapping files: no child starts", text)


def test_bad_config():
    write_team({"enabled": True, "roles": {"helper": {"provider": "anthropic"}}})
    code, out, api = run(lambda body: "hi")
    check(code != 0 and "needs a description" in out and not api.bodies, "an invalid team.json stops pikachu before any request", out)
    write_team({"enabled": True, "roles": {"helper": {"description": "x", "provider": "openai"}}})
    code, out, api = run(lambda body: "hi")
    check(code != 0 and "role helper" in out and not api.bodies, "a role whose provider isn't set up is found at startup", out)


def test_project_file_needs_trust():
    write_team({})
    write_team({"enabled": True}, pathlib.Path(fixture.ws, ".pikachu"))
    code, out, api = run(lambda body: "hi", "-y")
    check(code == 0 and "not trusted" in out and "task" not in tool_names(api.bodies[0]), "an untrusted project file is skipped",
          out)


def test_team_command():
    write_team({"roles": {"reviewer": {"description": "Reviews.", "model": "claude-haiku-5-5"}}})
    api = fixture.Api(["x"])
    p = subprocess.run([fixture.AX, "team"], cwd=fixture.ws, env=api.env, capture_output=True, text=True, timeout=30)
    out = p.stdout + p.stderr
    check(p.returncode == 0 and "team mode is off" in out and "reviewer  anthropic/claude-haiku-5-5" in out and "worker" in out,
          "pikachu team lists the roles and their models", out)


def test_approvals_relayed():
    write_team({"enabled": True})
    script = Script({"action": "run", "tasks": [{"id": "solo", "role": "worker", "prompt": "write", "files": ["s.txt"]}]},
                    {"solo": [[["write_file", {"path": "s.txt", "content": "S"}]], "done"]})
    code, screens, api = fixture.on_terminal([script], ["y"], args=("--no-save", "--no-undo", "hi"))
    check(code == 0 and len(screens) == 1 and "task solo (worker, anthropic/" in screens[0], "a child's approval names its task",
          "\n".join(screens))
    check(pathlib.Path(fixture.ws, "s.txt").read_text() == "S", "and the approved write happens")


def test_undo():
    write_team({})
    pathlib.Path(fixture.ws, "keep.txt").write_text("before")
    script = Script({"action": "run", "tasks": [{"id": "one", "role": "worker", "prompt": "p", "files": ["keep.txt"]},
                                                {"id": "two", "role": "worker", "prompt": "q", "files": ["new.txt"]}]},
                    {"one": [[["read_file", {"path": "keep.txt"}]], [["write_file", {"path": "keep.txt", "content": "after"}]], "ok"],
                     "two": [[["write_file", {"path": "new.txt", "content": "N"}]], "ok"]})
    code, out, api = run(script, "-y", "--team", undo=True)
    check(code == 0 and pathlib.Path(fixture.ws, "keep.txt").read_text() == "after", "the children changed the files", out)
    p = subprocess.run([fixture.AX, "undo", "-y"], cwd=fixture.ws, env=api.env, capture_output=True, text=True, timeout=30)
    check(p.returncode == 0 and pathlib.Path(fixture.ws, "keep.txt").read_text() == "before" and
          not pathlib.Path(fixture.ws, "new.txt").exists(), "pikachu undo puts back what the whole group changed", p.stdout + p.stderr)


for test in (test_undo, test_off_by_default, test_parallel_group, test_rejected_before_start, test_bad_config,
             test_project_file_needs_trust, test_team_command, test_approvals_relayed):
    with tempfile.TemporaryDirectory(prefix="gx_team_") as work, ExitStack() as servers:
        fixture.work = os.path.realpath(work)
        fixture.ws = str(pathlib.Path(fixture.work, "ws"))
        fixture.servers = servers
        pathlib.Path(fixture.ws).mkdir()
        test()
print("all team tests passed")
