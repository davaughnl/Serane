"""Mock MCP server. argv[1]: 'legacy' (initialize handshake) or 'modern' (2026-07-28, _meta)."""
import json, sys

MODE = sys.argv[1] if len(sys.argv) > 1 else "legacy"
TOOLS = [
    {"name": "add", "description": "Add two numbers", "annotations": {"readOnlyHint": True},
     "inputSchema": {"type": "object", "properties": {"a": {"type": "number"}, "b": {"type": "number"}}, "required": ["a", "b"]}},
    {"name": "fds", "description": "List open fds", "annotations": {"readOnlyHint": True}, "inputSchema": {"type": "object"}},
    {"name": "shout.text", "description": "Uppercase text",
     "inputSchema": {"type": "object", "properties": {"text": {"type": "string"}}}},
]
initialized = False

def send(m):
    sys.stdout.write(json.dumps(m) + "\n"); sys.stdout.flush()

print(f"mock mcp ({MODE}) starting", file=sys.stderr)
for line in sys.stdin:
    msg = json.loads(line)
    mid, method, params = msg.get("id"), msg.get("method"), msg.get("params") or {}
    if mid is None:
        if method == "notifications/initialized": initialized = True
        continue
    if MODE == "modern":
        meta = params.get("_meta", {})
        if method == "server/discover":
            send({"jsonrpc": "2.0", "id": mid, "result": {"supportedVersions": ["2026-07-28"], "capabilities": {"tools": {}}}}); continue
        if meta.get("io.modelcontextprotocol/protocolVersion") != "2026-07-28":
            send({"jsonrpc": "2.0", "id": mid, "error": {"code": -32022, "message": "missing version"}}); continue
    else:
        if method == "server/discover":
            send({"jsonrpc": "2.0", "id": mid, "error": {"code": -32601, "message": "Method not found"}}); continue
        if method == "initialize":
            send({"jsonrpc": "2.0", "id": mid, "result": {"protocolVersion": "2025-11-25", "capabilities": {"tools": {}},
                  "serverInfo": {"name": "mock", "version": "1"}}}); continue
        if not initialized:
            send({"jsonrpc": "2.0", "id": mid, "error": {"code": -32002, "message": "not initialized"}}); continue
    if method == "tools/list":
        # two pages to exercise pagination
        if params.get("cursor") == "p2":
            send({"jsonrpc": "2.0", "id": mid, "result": {"tools": TOOLS[1:]}})
        else:
            send({"jsonrpc": "2.0", "id": mid, "result": {"tools": TOOLS[:1], "nextCursor": "p2"}})
    elif method == "tools/call":
        a = params.get("arguments", {})
        if params["name"] == "fds":
            import os
            send({"jsonrpc": "2.0", "id": mid, "result": {"content": [{"type": "text", "text": " ".join(sorted(os.listdir("/dev/fd"), key=int))}]}})
        elif params["name"] == "add":
            send({"jsonrpc": "2.0", "id": mid, "result": {"content": [{"type": "text", "text": str(a["a"] + a["b"])}]}})
        else:
            send({"jsonrpc": "2.0", "id": mid, "result": {"content": [{"type": "text", "text": a.get("text", "").upper()}], "isError": False}})
    else:
        send({"jsonrpc": "2.0", "id": mid, "error": {"code": -32601, "message": "Method not found"}})
