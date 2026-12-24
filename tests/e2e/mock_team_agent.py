"""Mock ACP agent for team tasks. The task's prompt holds "DO:" and a JSON list of steps. argv[1]: log file."""
import json, os, subprocess, sys, time

log = open(sys.argv[1], "a")
options = [{"id": "m", "category": "model", "type": "select", "currentValue": "big",
            "options": [{"value": "big", "name": "Big"}, {"value": "small-2", "name": "Small 2"}]}]


def note(**what):
    log.write(json.dumps({"pid": os.getpid(), **what}) + "\n")
    log.flush()


def send(m):
    sys.stdout.write(json.dumps({"jsonrpc": "2.0", **m}) + "\n")
    sys.stdout.flush()


def update(**u):
    send({"method": "session/update", "params": {"sessionId": "s", "update": u}})


def say(text):
    update(sessionUpdate="agent_message_chunk", content={"type": "text", "text": text})


def ask(call):
    update(sessionUpdate="tool_call", toolCallId="p", status="pending", **call)
    send({"id": 900, "method": "session/request_permission", "params": {"sessionId": "s", "toolCall": {"toolCallId": "p"}, "options": [
        {"optionId": "always", "name": "Always", "kind": "allow_always"}, {"optionId": "ok", "name": "Yes", "kind": "allow_once"},
        {"optionId": "no", "name": "No", "kind": "reject_once"}]}})
    return json.loads(sys.stdin.readline())["result"]["outcome"].get("optionId", "cancelled")


def run(steps):
    for what, *args in steps:
        if what == "write":
            os.makedirs(os.path.dirname(args[0]) or ".", exist_ok=True)
            open(args[0], "w").write(args[1])
        elif what == "chmod": os.chmod(args[0], 0o755)
        elif what == "delete": os.remove(args[0])
        elif what == "link": os.symlink(args[1], args[0])
        elif what == "say": say(args[0])
        elif what == "tool": update(sessionUpdate="tool_call", toolCallId="t", title=args[0], kind="other")
        elif what == "ask": note(asked=args[0], answer=ask(args[0]))
        elif what == "sh": note(sh=args[0], out=subprocess.run(args[0], shell=True, capture_output=True, text=True).stdout)
        elif what == "sleep": time.sleep(args[0])
        elif what == "give up": return "cancelled"
        elif what == "exit":
            print("the agent broke", file=sys.stderr, flush=True)
            os._exit(3)
    return "end_turn"


for line in sys.stdin:
    m = json.loads(line)
    method, mid, p = m.get("method"), m.get("id"), m.get("params", {})
    if method == "initialize": send({"id": mid, "result": {"protocolVersion": 1, "agentCapabilities": {}, "authMethods": []}})
    elif method == "session/new":
        note(cwd=p["cwd"], here=os.getcwd())
        if os.environ.get("MOCK_SIGNED_OUT"): send({"id": mid, "error": {"code": -32000, "message": "Authentication required"}})
        else: send({"id": mid, "result": {"sessionId": "s", "configOptions": options}})
    elif method == "session/set_config_option":
        note(option=[p["configId"], p["value"]])
        send({"id": mid, "result": {"configOptions": options}})
    elif method == "session/prompt":
        text = p["prompt"][0]["text"]
        note(prompt=text)
        stop = run(json.JSONDecoder().raw_decode(text.split("DO:", 1)[1])[0])
        update(sessionUpdate="usage_update", used=10, size=100, cost={"amount": 0.25, "currency": "USD"})
        send({"id": mid, "result": {"stopReason": stop}})
