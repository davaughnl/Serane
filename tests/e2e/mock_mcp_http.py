"""Mock legacy Streamable HTTP MCP server: session id header, SSE reply for tools/call."""
import json, sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        msg = json.loads(self.rfile.read(int(self.headers["content-length"])))
        method, mid = msg.get("method"), msg.get("id")
        if self.headers.get("authorization") != "Bearer secret":
            self.send_response(401); self.end_headers(); return
        if method == "server/discover":
            self.send_response(400); self.send_header("content-type", "text/plain"); self.end_headers()
            self.wfile.write(b"Bad Request: no session"); return
        if mid is None:
            self.send_response(202); self.end_headers(); return
        if method != "initialize" and self.headers.get("mcp-session-id") != "sess-42":
            self.send_response(400); self.end_headers(); return
        if method == "initialize":
            body = {"jsonrpc": "2.0", "id": mid, "result": {"protocolVersion": "2025-06-18", "capabilities": {"tools": {}}, "serverInfo": {"name": "h"}}}
            self.send_response(200); self.send_header("content-type", "application/json"); self.send_header("mcp-session-id", "sess-42"); self.end_headers()
            self.wfile.write(json.dumps(body).encode()); return
        if method == "tools/list":
            body = {"jsonrpc": "2.0", "id": mid, "result": {"tools": [{"name": "echo", "description": "Echo back", "inputSchema": {"type": "object", "properties": {"msg": {"type": "string"}}}}]}}
            self.send_response(200); self.send_header("content-type", "application/json"); self.end_headers()
            self.wfile.write(json.dumps(body).encode()); return
        if method == "tools/call":
            self.send_response(200); self.send_header("content-type", "text/event-stream"); self.end_headers()
            self.wfile.write(b'event: message\ndata: {"jsonrpc":"2.0","method":"notifications/progress","params":{"progressToken":1,"progress":1}}\n\n')
            res = {"jsonrpc": "2.0", "id": mid, "result": {"content": [{"type": "text", "text": "echo: " + msg["params"]["arguments"].get("msg", "")}]}}
            self.wfile.write(("event: message\ndata: " + json.dumps(res) + "\n\n").encode()); return

ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
