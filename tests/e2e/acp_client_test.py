"""Drives `ax acp` like an editor would. argv: ax binary, workspace dir, mcp script path."""
import json, subprocess, sys, threading, queue, os

ax, cwd, mcp_script = sys.argv[1], sys.argv[2], sys.argv[3]
p = subprocess.Popen([ax, "acp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, bufsize=1)
inbox = queue.Queue()
threading.Thread(target=lambda: [inbox.put(json.loads(l)) for l in p.stdout], daemon=True).start()
nid = 0
def send(m): p.stdin.write(json.dumps(m) + "\n"); p.stdin.flush()
def request(method, params):
    global nid; nid += 1; send({"jsonrpc": "2.0", "id": nid, "method": method, "params": params}); return nid

updates, permissions = [], []
def wait_for(rid, answer_permission="allow"):
    while True:
        m = inbox.get(timeout=20)
        if m.get("id") == rid and "method" not in m: return m
        if m.get("method") == "session/update": updates.append(m["params"]["update"])
        elif m.get("method") == "session/request_permission":
            permissions.append(m["params"])
            outcome = {"outcome": "selected", "optionId": answer_permission} if answer_permission else {"outcome": "cancelled"}
            send({"jsonrpc": "2.0", "id": m["id"], "result": {"outcome": outcome}})
        else:
            print("UNEXPECTED", m)

r = wait_for(request("initialize", {"protocolVersion": 1, "clientCapabilities": {"fs": {"readTextFile": False, "writeTextFile": False}, "terminal": False}, "clientInfo": {"name": "test", "version": "0"}}))
print("initialize:", r["result"]["protocolVersion"], r["result"]["agentInfo"], r["result"]["agentCapabilities"]["mcpCapabilities"])
r = wait_for(request("session/new", {"cwd": cwd, "mcpServers": [
    {"name": "editor", "command": "/usr/bin/python3", "args": ["-I", mcp_script, "legacy"], "env": [{"name": "X", "value": "1"}]}]}))
sid = r["result"]["sessionId"]
print("session:", sid[:3], "modes:", [m["id"] for m in r["result"]["modes"]["availableModes"]], "config:", [(o["id"], o["currentValue"]) for o in r["result"]["configOptions"]])

r = wait_for(request("session/set_config_option", {"sessionId": sid, "configId": "effort", "value": "low"}))
print("set effort ->", [o["currentValue"] for o in r["result"]["configOptions"]])

r = wait_for(request("session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": "do it"}, {"type": "resource", "resource": {"uri": "file:///x.txt", "text": "ctx"}}]}))
print("stopReason:", r["result"]["stopReason"])
kinds = [u["sessionUpdate"] for u in updates]
print("update kinds:", sorted(set(kinds)))
for u in updates:
    if u["sessionUpdate"] == "tool_call": print("  tool_call:", u["title"], u["kind"], u.get("locations"))
    if u["sessionUpdate"] == "tool_call_update" and u.get("status") in ("completed", "failed"):
        c = u["content"][0]
        print("  done:", u["toolCallId"], u["status"], c["type"], (c.get("path") or c.get("content", {}).get("text", ""))[-60:].replace("\n", " "))
    if u["sessionUpdate"] == "agent_message_chunk": print("  text:", u["content"]["text"][:120])
print("permissions asked:", [x["toolCall"]["title"] for x in permissions])
print("file:", open(os.path.join(cwd, "made.txt")).read().strip())

# second prompt: reject the permission -> tool denied, turn ends
updates.clear(); permissions.clear()
r = wait_for(request("session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": "again"}]}), answer_permission="reject")
print("second stopReason:", r["result"]["stopReason"], "failed tools:", sum(1 for u in updates if u.get("status") == "failed"))
p.stdin.close(); p.wait(timeout=5)
print("exit code:", p.returncode)
