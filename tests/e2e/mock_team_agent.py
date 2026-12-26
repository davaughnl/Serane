"""Mock ACP agent for team tasks. The task's prompt holds "DO:" and a JSON list of steps. argv[1]: log file."""
import json
import os
from pathlib import Path
import subprocess
import sys
import time

LOG = open(sys.argv[1], "a")
CONFIG = [{"id": "m", "category": "model", "type": "select", "currentValue": "big",
           "options": [{"value": "big", "name": "Big"}, {"value": "small-2", "name": "Small 2"}]}]
PERMISSIONS = [{"optionId": option, "name": name, "kind": kind} for option, name, kind in (
    ("always", "Always", "allow_always"), ("ok", "Yes", "allow_once"), ("no", "No", "reject_once"))]


class Stop(Exception):
    """A step ends the turn early, with this stop reason."""


def note(**what):
    print(json.dumps({"pid": os.getpid(), **what}), file=LOG, flush=True)


def send(**message):
    print(json.dumps({"jsonrpc": "2.0", **message}), flush=True)


def update(**fields):
    send(method="session/update", params={"sessionId": "s", "update": fields})


# ---- The steps a prompt can ask for, by name.

def write(path, text):
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    Path(path).write_text(text)


def say(text):
    update(sessionUpdate="agent_message_chunk", content={"type": "text", "text": text})


def ask(call):
    """Asks for permission to make a tool call, and notes the answer."""
    update(sessionUpdate="tool_call", toolCallId="p", status="pending", **call)
    send(id=900, method="session/request_permission",
         params={"sessionId": "s", "toolCall": {"toolCallId": "p"}, "options": PERMISSIONS})
    outcome = json.loads(sys.stdin.readline())["result"]["outcome"]
    note(asked=call, answer=outcome.get("optionId", "cancelled"))


def shell(command):
    note(sh=command, out=subprocess.run(command, shell=True, capture_output=True, text=True).stdout)


def give_up():
    raise Stop("cancelled")


def crash():
    print("the agent broke", file=sys.stderr, flush=True)
    os._exit(3)


STEPS = {
    "write": write,
    "chmod": lambda path: os.chmod(path, 0o755),
    "delete": os.remove,
    "link": lambda path, target: os.symlink(target, path),
    "say": say,
    "tool": lambda title: update(sessionUpdate="tool_call", toolCallId="t", title=title, kind="other"),
    "ask": ask,
    "sh": shell,
    "sleep": time.sleep,
    "give up": give_up,
    "exit": crash,
}


def run(steps):
    try:
        for name, *args in steps:
            if name in STEPS:
                STEPS[name](*args)
    except Stop as stop:
        return str(stop)
    return "end_turn"


# ---- The requests a client makes, by method. Each returns the fields of the reply.

def initialize(params):
    return {"result": {"protocolVersion": 1, "agentCapabilities": {}, "authMethods": []}}


def new_session(params):
    note(cwd=params["cwd"], here=os.getcwd())
    if os.environ.get("MOCK_SIGNED_OUT"):
        return {"error": {"code": -32000, "message": "Authentication required"}}
    return {"result": {"sessionId": "s", "configOptions": CONFIG}}


def set_option(params):
    note(option=[params["configId"], params["value"]])
    return {"result": {"configOptions": CONFIG}}


def prompt(params):
    text = params["prompt"][0]["text"]
    note(prompt=text)
    steps, _ = json.JSONDecoder().raw_decode(text.split("DO:", 1)[1])
    stop = run(steps)
    update(sessionUpdate="usage_update", used=10, size=100, cost={"amount": 0.25, "currency": "USD"})
    return {"result": {"stopReason": stop}}


METHODS = {"initialize": initialize, "session/new": new_session, "session/set_config_option": set_option,
           "session/prompt": prompt}

for line in sys.stdin:
    request = json.loads(line)
    handler = METHODS.get(request.get("method"))
    if handler:
        send(id=request.get("id"), **handler(request.get("params", {})))
