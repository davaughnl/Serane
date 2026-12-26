"""Mock MCP server. argv[1]: 'legacy' (initialize handshake) or 'modern' (2026-07-28, _meta)."""
import json, os, sys

MODE = sys.argv[1] if len(sys.argv) > 1 else "legacy"


def tool(name, description, properties=None, required=None, read_only=False):
    schema = {"type": "object"}
    if properties:
        schema["properties"] = {key: {"type": kind} for key, kind in properties.items()}
    if required:
        schema["required"] = required
    hints = {"annotations": {"readOnlyHint": True}} if read_only else {}
    return {"name": name, "description": description, **hints, "inputSchema": schema}


TOOLS = [
    tool("add", "Add two numbers", {"a": "number", "b": "number"}, ["a", "b"], read_only=True),
    tool("fds", "List open fds", read_only=True),
    tool("shout.text", "Uppercase text", {"text": "string"}),
]


class Refused(Exception):
    def __init__(self, code, message):
        self.error = {"code": code, "message": message}


def text(value, **extra):
    return {"content": [{"type": "text", "text": value}], **extra}


def call(name, args):
    if name == "fds":
        return text(" ".join(sorted(os.listdir("/dev/fd"), key=int)))
    if name == "add":
        return text(str(args["a"] + args["b"]))
    return text(args.get("text", "").upper(), isError=False)


class Server:
    def __init__(self):
        self.initialized = False

    def handshake(self, method, params):
        """The answer to a request that is part of getting connected, else None once requests may be made."""
        if MODE == "modern":
            if method == "server/discover":
                return {"supportedVersions": ["2026-07-28"], "capabilities": {"tools": {}}}
            if params.get("_meta", {}).get("io.modelcontextprotocol/protocolVersion") != "2026-07-28":
                raise Refused(-32022, "missing version")
            return None
        if method == "server/discover":
            raise Refused(-32601, "Method not found")
        if method == "initialize":
            return {"protocolVersion": "2025-11-25", "capabilities": {"tools": {}},
                    "serverInfo": {"name": "mock", "version": "1"}}
        if not self.initialized:
            raise Refused(-32002, "not initialized")
        return None

    def answer(self, method, params):
        connecting = self.handshake(method, params)
        if connecting is not None:
            return connecting
        if method == "tools/list":  # two pages to exercise pagination
            return {"tools": TOOLS[1:]} if params.get("cursor") == "p2" else {"tools": TOOLS[:1], "nextCursor": "p2"}
        if method == "tools/call":
            return call(params["name"], params.get("arguments", {}))
        raise Refused(-32601, "Method not found")

    def serve(self):
        for line in sys.stdin:
            msg = json.loads(line)
            method = msg.get("method")
            if msg.get("id") is None:
                self.initialized |= method == "notifications/initialized"
                continue
            try:
                outcome = {"result": self.answer(method, msg.get("params") or {})}
            except Refused as refused:
                outcome = {"error": refused.error}
            print(json.dumps({"jsonrpc": "2.0", "id": msg["id"], **outcome}), flush=True)


print(f"mock mcp ({MODE}) starting", file=sys.stderr)
Server().serve()
