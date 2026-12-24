"""Scripted mock of the Messages streaming API.
argv: port, steps.json, log file. steps.json is a list; step i is used when the
request carries i tool_result messages. A step is a list of [name, input] tool calls,
or a string (final text). The final text gets the last tool results appended."""
import json, sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT, STEPS, LOG = int(sys.argv[1]), json.load(open(sys.argv[2])), sys.argv[3]

def sse(ev, data): return f"event: {ev}\ndata: {json.dumps(data)}\n\n".encode()

class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["content-length"])))
        with open(LOG, "a") as f: f.write(json.dumps(body) + "\n")
        result_msgs = [m for m in body["messages"] if m["role"] == "user" and any(b.get("type") == "tool_result" for b in m["content"])]
        step = STEPS[min(len(result_msgs), len(STEPS) - 1)]
        out = sse("message_start", {"type": "message_start", "message": {"usage": {"input_tokens": 10}}})
        if "compaction" in body:  # on-demand: the whole block in content_block_start, no deltas
            out += sse("content_block_start", {"type": "content_block_start", "index": 0, "content_block": {"type": "compaction", "content": "SUMMARY OF %d MESSAGES" % len(body["messages"]), "signature": "SIG"}})
            out += sse("content_block_stop", {"type": "content_block_stop", "index": 0})
            out += sse("message_delta", {"type": "message_delta", "delta": {"stop_reason": "compaction"}, "usage": {"output_tokens": 0}})
            out += sse("message_stop", {"type": "message_stop"})
            self.send_response(200); self.send_header("content-type", "text/event-stream"); self.end_headers()
            self.wfile.write(out); return
        if isinstance(step, dict):  # threshold compaction streamed with deltas, then text
            out += sse("content_block_start", {"type": "content_block_start", "index": 0, "content_block": {"type": "compaction", "content": None}})
            for part in step["compact"].split(" "):
                out += sse("content_block_delta", {"type": "content_block_delta", "index": 0, "delta": {"type": "compaction_delta", "content": part + " "}})
            out += sse("content_block_stop", {"type": "content_block_stop", "index": 0})
            step = step["then"]
            idx = 1
        else:
            idx = 0
        if isinstance(step, str):
            last = result_msgs[-1]["content"] if result_msgs else []
            text = step + " " + " | ".join(
                (b["content"] if isinstance(b["content"], str) else b["content"][0].get("text", "")) for b in last)
            out += sse("content_block_start", {"type": "content_block_start", "index": idx, "content_block": {"type": "text", "text": ""}})
            out += sse("content_block_delta", {"type": "content_block_delta", "index": idx, "delta": {"type": "text_delta", "text": text}})
            out += sse("content_block_stop", {"type": "content_block_stop", "index": idx})
            stop = "end_turn"
        else:
            for i, (name, inp) in enumerate(step):
                out += sse("content_block_start", {"type": "content_block_start", "index": i, "content_block": {"type": "tool_use", "id": f"t{len(result_msgs)}_{i}", "name": name, "input": {}}})
                out += sse("content_block_delta", {"type": "content_block_delta", "index": i, "delta": {"type": "input_json_delta", "partial_json": json.dumps(inp)}})
                out += sse("content_block_stop", {"type": "content_block_stop", "index": i})
            stop = "tool_use"
        out += sse("message_delta", {"type": "message_delta", "delta": {"stop_reason": stop}, "usage": {"output_tokens": 5}})
        out += sse("message_stop", {"type": "message_stop"})
        self.send_response(200); self.send_header("content-type", "text/event-stream"); self.end_headers()
        self.wfile.write(out)

ThreadingHTTPServer(("127.0.0.1", PORT), H).serve_forever()
