"""Mock ACP agent (like claude-agent-acp) for testing `serane -a`. argv[1]: log file."""
import json, sys

log = open(sys.argv[1], "a")
authed = False
nid = 1000
pending = {}

def send(m): sys.stdout.write(json.dumps(m) + "\n"); sys.stdout.flush()
def update(sid, u): send({"jsonrpc": "2.0", "method": "session/update", "params": {"sessionId": sid, "update": u}})
def call(method, params):
    global nid; nid += 1; send({"jsonrpc": "2.0", "id": nid, "method": method, "params": params})
    while True:  # wait for that response, logging anything else
        m = json.loads(sys.stdin.readline())
        if m.get("id") == nid and "method" not in m: return m
        log.write("while waiting: " + json.dumps(m) + "\n"); log.flush()

for line in sys.stdin:
    m = json.loads(line); method, mid, p = m.get("method"), m.get("id"), m.get("params", {})
    log.write(json.dumps(m) + "\n"); log.flush()
    if method == "initialize":
        send({"jsonrpc": "2.0", "id": mid, "result": {"protocolVersion": 1, "agentInfo": {"name": "mock", "version": "9.9"},
              "agentCapabilities": {"mcpCapabilities": {"http": True}}, "authMethods": [{"id": "login", "name": "Mock login", "description": "pretend"}]}})
    elif method == "authenticate":
        authed = True; send({"jsonrpc": "2.0", "id": mid, "result": {}})
    elif method == "session/new":
        if not authed:
            send({"jsonrpc": "2.0", "id": mid, "error": {"code": -32000, "message": "Authentication required"}}); continue
        send({"jsonrpc": "2.0", "id": mid, "result": {"sessionId": "s1",
              "modes": {"availableModes": [{"id": "default", "name": "Default"}, {"id": "plan", "name": "Plan"}], "currentModeId": "default"},
              "configOptions": [{"id": "model", "name": "Model", "category": "model", "type": "select", "currentValue": "big",
                                 "options": [{"value": "big", "name": "Big"}, {"value": "small", "name": "Small"}]}]}})
    elif method == "session/set_config_option":
        send({"jsonrpc": "2.0", "id": mid, "result": {"configOptions": [{"id": "model", "category": "model", "type": "select", "currentValue": p["value"], "options": []}]}})
    elif method == "session/set_mode":
        send({"jsonrpc": "2.0", "id": mid, "result": {}})
        update(p["sessionId"], {"sessionUpdate": "current_mode_update", "currentModeId": p["modeId"]})
    elif method == "session/prompt":
        sid = p["sessionId"]
        update(sid, {"sessionUpdate": "agent_thought_chunk", "content": {"type": "text", "text": "thinking about it"}})
        update(sid, {"sessionUpdate": "plan", "entries": [{"content": "read file", "priority": "high", "status": "in_progress"}, {"content": "reply", "priority": "low", "status": "pending"}]})
        update(sid, {"sessionUpdate": "tool_call", "toolCallId": "c1", "title": "Read notes.txt", "kind": "read", "status": "pending",
                     "rawInput": {"command": ["sed", "-n", "2p", "notes.txt"]}})
        perm = call("session/request_permission", {"sessionId": sid, "toolCall": {"toolCallId": "c1", "title": "Read notes.txt",
                    "content": [{"type": "diff", "path": "/w/notes.txt", "oldText": "one\ntwo\nthree\n", "newText": "one\nTWO!\nthree\n"}]},
                    "options": [{"optionId": "ok", "name": "Allow", "kind": "allow_once"}, {"optionId": "no", "name": "Reject", "kind": "reject_once"}]})
        outcome = perm["result"]["outcome"]
        if outcome.get("optionId") == "ok":
            r = call("fs/read_text_file", {"sessionId": sid, "path": p["_cwd"] if "_cwd" in p else LOGCWD + "/notes.txt", "line": 2, "limit": 1}) if False else None
        send_text = "denied"
        if outcome.get("optionId") == "ok":
            import os
            r = call("fs/read_text_file", {"sessionId": sid, "path": os.environ["NOTES"], "line": 2, "limit": 1})
            send_text = r["result"]["content"].strip()
            update(sid, {"sessionUpdate": "tool_call_update", "toolCallId": "c1", "status": "completed",
                         "content": [{"type": "content", "content": {"type": "text", "text": "line2=" + send_text}}]})
            w = call("fs/write_text_file", {"sessionId": sid, "path": os.environ["NOTES"] + ".out", "content": "written by agent\n"})
        else:
            update(sid, {"sessionUpdate": "tool_call_update", "toolCallId": "c1", "status": "failed"})
        update(sid, {"sessionUpdate": "agent_message_chunk", "content": {"type": "text", "text": "The second line is: " + send_text}})
        update(sid, {"sessionUpdate": "usage_update", "used": 1234, "size": 200000, "cost": {"amount": 0.01, "currency": "USD"}})
        send({"jsonrpc": "2.0", "id": mid, "result": {"stopReason": "end_turn"}})
    elif mid is not None:
        send({"jsonrpc": "2.0", "id": mid, "error": {"code": -32601, "message": "nope"}})
