"""Team mode: the orchestrator runs child agents in parallel through the `task` tool, within their limits."""
import json
import os
import pathlib
import signal
import subprocess
import sys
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


def documented_roles_name_real_providers():
    """The team.json in docs/subagents.md can be copied: `serane team` knows every provider it names."""
    doc = pathlib.Path(__file__).resolve().parents[2] / "docs" / "subagents.md"
    blocks = doc.read_text().split("```json\n")[1:]
    config = next(b.split("```")[0] for b in blocks if '"roles"' in b.split("```")[0])
    with tempfile.TemporaryDirectory() as home:
        state = pathlib.Path(home, ".serane")
        (state / "roles").mkdir(parents=True)
        (state / "roles" / "reviewer.md").write_text("Review.")
        (state / "team.json").write_text(config)
        run = subprocess.run([os.path.abspath(sys.argv[1]), "team"], cwd=home, env={"HOME": home, "PATH": "/usr/bin:/bin"},
                             capture_output=True, text=True, timeout=30)
    check("reviewer" in run.stdout and "unknown provider" not in run.stdout, "the documented team.json is valid",
          run.stdout + run.stderr)


documented_roles_name_real_providers()


def tool_names(body):
    return [t["name"] for t in body.get("tools", [])]


def in_workspace(name):
    return pathlib.Path(fixture.ws, name)


def text_of(name):
    path = in_workspace(name)
    return path.read_text() if path.exists() else None


def serane(*args, env):
    """Runs a serane command in the project; returns its exit code and output."""
    p = subprocess.run([fixture.AX, *args], cwd=fixture.ws, env=env, capture_output=True, text=True, timeout=30)
    return p.returncode, p.stdout + p.stderr


def git(*args):
    subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.com", *args], cwd=fixture.ws, check=True, capture_output=True)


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
    path = pathlib.Path(where or pathlib.Path(fixture.work, "home", ".serane"), "team.json")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(text))


def test_off_by_default():
    write_team({"roles": {"reviewer": {"description": "Reviews."}}})
    code, out, api = run(lambda body: "hello", "-y")
    check(code == 0 and "task" not in tool_names(api.bodies[0]), "without --team there is no task tool", out)
    code, out, api = run(lambda body: "hello", "-y", env={"SERANE_TEAM": "on"})
    check(code == 0 and "task" in tool_names(api.bodies[0]), "SERANE_TEAM=on offers it", out)
    code, out, api = run(lambda body: "hello", "-y", "--no-team", env={"SERANE_TEAM": "on"})
    check(code == 0 and "task" not in tool_names(api.bodies[0]), "--no-team wins over SERANE_TEAM", out)


def test_parallel_group():
    write_team({"maxParallel": 4, "roles": {"reviewer": {"description": "Reviews finished work.", "tools": ["read_file"],
                                                         "instructions": "Be strict about edge cases."}}})
    in_workspace("shared.txt").write_text("contract")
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
    code, out, api = run(script, "-y", "--team", env={"SERANE_USAGE_LOG": str(usage)})
    check(code == 0, "the turn finishes", out)
    check(in_workspace("a.txt").read_text() == "A" and in_workspace("out/b.txt").read_text() == "B",
          "each child wrote its own file", out)
    check(not in_workspace("x.txt").exists(), "a read-only role can't write")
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
    check(set(tool_names(alpha)) == {"read_file", "apply_patch", "bash", "exec", "tools"}, "workers get the worker tools only",
          str(tool_names(alpha)))
    loader = next(t for t in alpha["tools"] if t["name"] == "tools")
    check("write_file{" in loader["description"] and "edit_file{" in loader["description"]
          and "process{" not in loader["description"] and "web_search{" not in loader["description"],
          "the loader offers only the worker's on-demand tools", loader["description"])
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
    check(code != 0 and "needs a description" in out and not api.bodies, "an invalid team.json stops serane before any request", out)
    write_team({"enabled": True, "roles": {"helper": {"description": "x", "provider": "openai"}}})
    code, out, api = run(lambda body: "hi")
    check(code != 0 and "role helper" in out and not api.bodies, "a role whose provider isn't set up is found at startup", out)


def test_project_file_needs_trust():
    write_team({})
    write_team({"enabled": True}, in_workspace(".serane"))
    code, out, api = run(lambda body: "hi", "-y")
    check(code == 0 and "not trusted" in out and "task" not in tool_names(api.bodies[0]), "an untrusted project file is skipped",
          out)


def test_team_command():
    write_team({"roles": {"reviewer": {"description": "Reviews.", "model": "claude-haiku-5-5"}}})
    code, out = serane("team", env=fixture.Api(["x"]).env)
    check(code == 0 and "team mode is off" in out and "reviewer  anthropic/claude-haiku-5-5" in out and "worker" in out,
          "serane team lists the roles and their models", out)


def test_approvals_relayed():
    write_team({"enabled": True})
    script = Script({"action": "run", "tasks": [{"id": "solo", "role": "worker", "prompt": "write", "files": ["s.txt"]}]},
                    {"solo": [[["write_file", {"path": "s.txt", "content": "S"}]], "done"]})
    code, screens, api = fixture.on_terminal([script], ["y"], args=("--no-save", "--no-undo", "hi"))
    check(code == 0 and len(screens) == 1 and "task solo (worker, anthropic/" in screens[0], "a child's approval names its task",
          "\n".join(screens))
    check(in_workspace("s.txt").read_text() == "S", "and the approved write happens")


def test_undo():
    write_team({})
    in_workspace("keep.txt").write_text("before")
    script = Script({"action": "run", "tasks": [{"id": "one", "role": "worker", "prompt": "p", "files": ["keep.txt"]},
                                                {"id": "two", "role": "worker", "prompt": "q", "files": ["new.txt"]}]},
                    {"one": [[["read_file", {"path": "keep.txt"}]], [["write_file", {"path": "keep.txt", "content": "after"}]], "ok"],
                     "two": [[["write_file", {"path": "new.txt", "content": "N"}]], "ok"]})
    code, out, api = run(script, "-y", "--team", undo=True)
    check(code == 0 and in_workspace("keep.txt").read_text() == "after", "the children changed the files", out)
    code, out = serane("undo", "-y", env=api.env)
    check(code == 0 and text_of("keep.txt") == "before" and text_of("new.txt") is None,
          "serane undo puts back what the whole group changed", out)


def agent_setup(roles=None, env=None):
    """A git project with uncommitted work, and an agent called mock. Returns what reads the agent's log."""
    log = pathlib.Path(fixture.work, "agent.jsonl")
    home = pathlib.Path(fixture.work, "home", ".serane")
    home.mkdir(parents=True, exist_ok=True)
    script = str(pathlib.Path(__file__).with_name("mock_team_agent.py"))
    (home / "agents.json").write_text(json.dumps({"agents": {
        "mock": {"label": "Mock Agent", "command": "python3", "args": [script, str(log)], "env": env or {}},
        "gone": {"label": "Gone", "command": "no-such-agent-program"}}}))
    write_team({"roles": roles or {"helper": {"description": "Helps.", "agent": "mock", "edits": True}}})
    ws = pathlib.Path(fixture.ws)
    (ws / "sub").mkdir()
    for name, text in {"mine.txt": "old", "other.txt": "theirs", "gone.txt": "x", ".gitignore": ".env\n", "sub/s.txt": "s"}.items():
        (ws / name).write_text(text)
    git("init", "-q")
    git("add", "-A")
    git("commit", "-qm", "start")
    (ws / "mine.txt").write_text("uncommitted")
    (ws / "new.txt").write_text("untracked")
    (ws / ".env").write_text("SECRET=1")
    return lambda key: [e[key] for e in map(json.loads, log.read_text().splitlines()) if key in e] if log.exists() else []


def one_task(steps, *args, env=None, undo=False, **task):
    """Runs one task in the mock agent; returns the exit code, output and what the orchestrator was told."""
    spec = {"id": "job", "role": "helper", "prompt": "DO:" + json.dumps(steps), **task}
    code, out, api = run(Script({"action": "run", "tasks": [spec]}, {}), "--team", *args, env=env, undo=undo)
    return code, out, json.dumps(results(api.bodies[-1]), ensure_ascii=False)


def test_agent_beside_provider():
    seen = agent_setup()
    steps = [["say", "let me look"], ["tool", "Look around"], ["sh", "cat mine.txt new.txt; ls -A; git status --short; git remote; git log --oneline"],
             ["write", "mine.txt", "agent"], ["write", "tools/run.sh", "#!/bin/sh\n"], ["chmod", "tools/run.sh"], ["delete", "gone.txt"],
             ["write", "other.txt", "stolen"], ["say", "agent report"]]
    script = Script({"action": "run", "tasks": [
        {"id": "theirs", "role": "helper", "prompt": "DO:" + json.dumps(steps), "files": ["mine.txt", "tools", "gone.txt"]},
        {"id": "ours", "role": "worker", "prompt": "write", "files": ["ours.txt"]}]},
        {"ours": [[["write_file", {"path": "ours.txt", "content": "O"}]], "worker report"]})
    code, out, api = run(script, "-y", "--team")
    told = json.dumps(results(api.bodies[-1]), ensure_ascii=False)
    check(code == 0 and "2 of 2 finished" in told and "agent report" in told and "worker report" in told,
          "one group runs another agent and an API provider", out + told)
    check("let me look" not in told and "Mock Agent, 0.25 USD" in told, "the report is its last message, with what it cost", told)
    check(text_of("mine.txt") == "agent" and text_of("ours.txt") == "O" and text_of("gone.txt") is None and
          os.access(in_workspace("tools/run.sh"), os.X_OK), "changes to its files are brought back", told)
    check(text_of("other.txt") == "theirs" and "Changed outside the task's files, so discarded: other.txt" in told,
          "changes to other files aren't, even with -y", told)
    look = seen("out")[0]
    check(look.startswith("uncommitteduntracked") and "SECRET" not in look and ".env" not in look.split() and "M mine.txt" in look and
          "start" in look and "origin" not in look, "it works in a copy with uncommitted work and history, without ignored files or a remote", look)
    cwd = seen("cwd")[0]
    check(cwd == seen("here")[0] and not cwd.startswith(fixture.ws) and not os.path.exists(cwd), "the copy is private, and deleted afterwards", cwd)
    check("private copy" in seen("prompt")[0] and "may only read" not in seen("prompt")[0], "the brief says where it is")
    task = next(t for t in api.bodies[0]["tools"] if t["name"] == "task")
    check("helper: Helps. Runs on: Mock Agent" in task["description"] and "worker" in task["description"] and "Runs on: your model" in task["description"],
          "the orchestrator knows what each role runs on", task["description"])
    check("› Look around" in out, "its steps are shown", out)


def test_agent_read_only():
    seen = agent_setup({"rev": {"description": "Reviews.", "agent": "mock"}})
    code, out, told = one_task([["write", "mine.txt", "agent"], ["say", "looked"]], "-y", role="rev")
    check(code == 0 and "looked" in told and text_of("mine.txt") == "uncommitted" and "discarded: mine.txt" in told,
          "an agent without edits can't change the project", told)
    code, out, told = one_task([], "-y", role="rev", files=["mine.txt"])
    check("role can't change files" in told and len(seen("prompt")) == 1, "and can't be given files", told)


def test_agent_approvals():
    seen = agent_setup()
    inside = {"title": "Edit", "kind": "edit", "locations": [{"path": "mine.txt"}]}
    outside = {"title": "Edit it", "kind": "edit", "locations": [{"path": fixture.ws + "/mine.txt"}]}
    steps = [["ask", inside], ["ask", outside], ["ask", {"title": "ls", "kind": "execute", "rawInput": {"command": ["zsh", "-lc", "ls"]}}],
             ["ask", {"title": "rm", "kind": "execute", "rawInput": {"command": "rm -rf /"}}], ["write", "mine.txt", "agent"], ["say", "ok"]]
    code, out, told = one_task(steps, files=["mine.txt"], env={"SERANE_APPROVALS": "auto"})
    check(seen("answer") == ["ok", "no", "ok", "no"], "work in the copy goes ahead; leaving it and risky commands are asked about", str(seen("answer")))
    check("The user declined: Edit it" in told and "rm -rf /" in told and text_of("mine.txt") == "agent", "auto mode keeps ordinary edits", told)
    in_workspace("mine.txt").write_text("uncommitted")
    code, out, told = one_task([["write", "mine.txt", "agent"], ["say", "ok"]], files=["mine.txt"], env={"SERANE_APPROVALS": "ask"})
    check(text_of("mine.txt") == "uncommitted" and "Not kept: mine.txt, because the user declined it" in told, "ask mode asks before a change is kept", told)

    code, out, told = one_task([["ask", outside], ["give up"]], env={"SERANE_APPROVALS": "auto"})
    check("stopped early, after an action was declined" in told and "cancelled" not in told, "an agent that gives up then wasn't cancelled", told)


def test_agent_conflicts():
    agent_setup()
    code, out, told = one_task([["write", fixture.ws + "/mine.txt", "meanwhile"], ["write", "mine.txt", "agent"], ["say", "ok"]], "-y", files=["mine.txt"])
    check(text_of("mine.txt") == "meanwhile" and "it changed in the project meanwhile" in told, "a file that changed meanwhile isn't overwritten", told)
    pathlib.Path(fixture.work, "elsewhere").mkdir()
    code, out, told = one_task([["link", "sub/out", fixture.work + "/elsewhere"], ["write", "sub/out/x", "X"], ["say", "ok"]], "-y", files=["sub"])
    check("Not kept: sub/out, because it isn't an ordinary file" in told and not in_workspace("sub/out").exists(), "links aren't brought back", told)


def test_agent_problems():
    agent_setup()
    code, out, told = one_task([["exit"]], "-y")
    check(code == 0 and "0 of 1 finished" in told and "the agent broke" in told, "an agent that crashes fails its task, with its own words", told)
    # What the task asks for, what the orchestrator must be told, and the point of it.
    refused = (({"agent": "gone"}, ["Gone isn't installed"], "an agent that isn't there"),
               ({"agent": "nope"}, ["unknown agent nope"], "or isn't known"),
               ({"model": "huge"}, ["has no model like huge", "small-2"], "a model it doesn't have"),
               ({"provider": "anthropic"}, ["can't take a provider"], "an agent's role can't take a provider"))
    for task, expected, point in refused:
        code, out, told = one_task([], "-y", **task)
        check(all(part in told for part in expected), point, told)


def test_agent_signed_out():
    agent_setup(env={"MOCK_SIGNED_OUT": "1"})
    code, out, told = one_task([], "-y")
    check("Mock Agent isn't signed in" in told and "serane -a mock" in told, "a signed-out agent says how to sign in", told)


def test_agent_for_one_task():
    seen = agent_setup({"rev": {"description": "Reviews."}})
    code, out, told = one_task([["say", "done here"]], "-y", role="worker", agent="mock", model="small")
    check("done here" in told and seen("option") == [["m", "small-2"]], "a task can choose an agent and its model", told)


def test_agent_needs_git():
    agent_setup()
    subprocess.run(["rm", "-rf", str(in_workspace(".git"))], check=True)
    code, out, told = one_task([], "-y")
    check("needs a git repository" in told, "without git it says why it can't run", told)


def test_agent_undo():
    agent_setup()
    code, out, told = one_task([["write", "mine.txt", "agent"], ["say", "ok"]], "-y", undo=True, files=["mine.txt"])
    check(text_of("mine.txt") == "agent", "the agent changed it", told)
    _, out = serane("undo", "-y", env=fixture.Api(["x"]).env)
    check(text_of("mine.txt") == "uncommitted", "serane undo puts it back", out)


def test_agent_cancel():
    seen = agent_setup()
    api = fixture.Api([Script({"action": "run", "tasks": [{"id": "job", "role": "helper", "files": ["mine.txt"], "prompt": "DO:" + json.dumps(
        [["write", "mine.txt", "agent"], ["sleep", 60]])}]}, {})])
    p = subprocess.Popen([fixture.AX, "--no-save", "--no-undo", "--no-instructions", "-y", "--team", "go"], cwd=fixture.ws, env=api.env,
                         stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for _ in range(200):
        if seen("prompt"): break
        time.sleep(0.05)
    time.sleep(0.3)
    p.send_signal(signal.SIGINT)
    out, _ = p.communicate(timeout=30)
    check(text_of("mine.txt") == "uncommitted", "Ctrl-C discards what the agent had done", out)
    check(not os.path.exists(seen("cwd")[0]) and subprocess.run(["kill", "-0", str(seen("pid")[0])], capture_output=True).returncode != 0,
          "and stops it and deletes its copy", out)


def test_team_trust_is_not_server_trust():
    """Saying yes to a project's team.json doesn't let its .mcp.json start programs."""
    write_team({"roles": {"reviewer": {"description": "Reviews."}}}, pathlib.Path(fixture.ws, ".serane"))
    in_workspace(".mcp.json").write_text(json.dumps({"mcpServers": {"x": {"command": "touch", "args": ["ran"]}}}))
    env = fixture.Api(["x"]).env
    asked = []

    def answer(out, fd):
        if not asked and b"Trust this folder? [y/N] " in out:
            asked.append(out)
            os.write(fd, b"y\n")

    out, code = fixture.on_pty(("team",), env, answer)
    check(asked and code == 0, "a project's team.json asks for trust", str(out))
    code, out = serane("team", env=env)
    check("Trust this folder" not in out and "not trusted" not in out, "and remembers the answer", out)
    code, out = serane("mcp", env=env)
    check("folder not trusted yet" in out and not in_workspace("ran").exists(),
          "the answer about the team doesn't start the project's MCP servers", out)


for test in (test_team_trust_is_not_server_trust, test_undo, test_off_by_default, test_parallel_group, test_rejected_before_start, test_bad_config,
             test_project_file_needs_trust, test_team_command, test_approvals_relayed, test_agent_beside_provider,
             test_agent_read_only, test_agent_approvals, test_agent_conflicts, test_agent_problems, test_agent_signed_out,
             test_agent_for_one_task, test_agent_needs_git, test_agent_undo, test_agent_cancel):
    with tempfile.TemporaryDirectory(prefix="gx_team_") as work, ExitStack() as servers:
        fixture.work = os.path.realpath(work)
        fixture.ws = str(pathlib.Path(fixture.work, "ws"))
        fixture.servers = servers
        pathlib.Path(fixture.ws).mkdir()
        test()
print("all team tests passed")
