"""End-to-end checks of ax with providers other than Anthropic, against mock servers. argv: ax binary."""
import base64, hashlib, http.server, json, os, pty, re, shutil, signal, stat, subprocess, sys, tempfile, threading, time
import urllib.error, urllib.parse, urllib.request

AX = os.path.abspath(sys.argv[1])
PNG = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg=="


def check(ok, what, detail=""):
    if not ok:
        raise SystemExit(f"FAIL: {what}\n{detail}")
    print("ok:", what)


def b64(data):
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode()


class Server:
    """Answers POST /v1/responses with script[i] (the last one repeats). See reply(). Requests for a summary
    get one and are kept apart. `routes` maps other paths to functions of (headers, form or None) -> (status, JSON)."""

    def __init__(self, script=("done",), routes=None):
        self.bodies, self.headers, self.paths, self.summaries, self.raw = [], [], [], [], []
        self.script, self.routes, self.lock = script, routes or {}, threading.Lock()
        server = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a): pass

            def answer(self, status, out):
                self.send_response(status)
                self.send_header("content-length", str(len(out)))
                self.end_headers()
                self.wfile.write(out)

            def do_GET(self): self.handle_one(None)

            def do_POST(self): self.handle_one(self.rfile.read(int(self.headers["content-length"])))

            def handle_one(self, data):
                with server.lock:
                    server.paths.append(self.path)
                    if self.path in server.routes:
                        form = None if data is None else dict(urllib.parse.parse_qsl(data.decode()))
                        status, out = server.routes[self.path](self.headers, form)
                        return self.answer(status, json.dumps(out).encode() if out is not None else b"")
                    if not self.path.endswith("/responses") or data is None:  # data None: a WebSocket upgrade
                        return self.answer(404, b"{}")
                    body = json.loads(data)
                    server.raw.append(json.loads(data))
                    # For OpenAI's models the instructions are the first input item. Put them back where the
                    # checks below look for them; test_instructions checks where they really are.
                    # A lite request (ChatGPT's GPT-5.6 on) offers its tools in an item before them: put those
                    # back in "tools" too.
                    first = (body.get("input") or [{}])[0]
                    if first.get("type") == "additional_tools":
                        body["input"].pop(0)
                        body["tools"] = [t for space in first["tools"] for t in space.get("tools", [space])]
                        first = (body.get("input") or [{}])[0]
                    if "instructions" not in body and first.get("role") == "developer":
                        body["instructions"] = body["input"].pop(0)["content"][0]["text"]
                    server.headers.append(dict(self.headers))
                    if body.get("tool_choice") == "none":
                        server.summaries.append(body)
                        return self.answer(*reply("THE SUMMARY", 1000 + len(server.summaries)))
                    server.bodies.append(body)
                    step = server.script[min(len(server.bodies), len(server.script)) - 1]
                    self.answer(*reply(step(body, self.headers) if callable(step) else step, len(server.bodies)))

        self.http = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=self.http.serve_forever, daemon=True).start()
        self.url = f"http://127.0.0.1:{self.http.server_port}"


def reply(step, n):
    """Text, [tool, input] calls, or a dict: {"do": either, "tokens", "cut", "incomplete": reason, "fail": code,
    "refuse", "raw": arguments for the call, "whole": no deltas} or {"http": status, "body"}."""
    opts, step = (step, step.get("do", "")) if isinstance(step, dict) else ({}, step)
    if "http" in opts:
        return opts["http"], json.dumps(opts["body"]).encode()
    items = [{"type": "reasoning", "id": f"rs_{n}", "summary": [{"type": "summary_text", "text": "thinking"}],
              "encrypted_content": f"ENC{n}"}]
    if isinstance(step, str):
        part = {"type": "refusal", "refusal": step} if opts.get("refuse") else {
            "type": "output_text", "text": step, "annotations": []}
        items.append({"type": "message", "id": f"msg_{n}", "role": "assistant", "status": "completed",
                      "phase": "final_answer", "content": [part]})
    else:
        items += [{"type": "function_call", "id": f"fc_{n}_{i}", "call_id": f"call_{n}_{i}", "name": name,
                   "arguments": opts.get("raw", json.dumps(arg)), "status": "completed"} for i, (name, arg) in enumerate(step)]
    events = [{"type": "response.created", "response": {}}]
    for i, item in enumerate(items):
        events.append({"type": "response.output_item.added", "output_index": i, "item": {"type": item["type"]}})
        if item["type"] == "reasoning":
            events.append({"type": "response.reasoning_summary_text.delta", "output_index": i, "delta": "thinking"})
        elif item["type"] == "message" and not opts.get("whole"):
            kind = "refusal" if opts.get("refuse") else "output_text"
            events.append({"type": f"response.{kind}.delta", "output_index": i, "delta": step})
        if opts.get("cut") and i == len(items) - 1:
            break
        events.append({"type": "response.output_item.done", "output_index": i, "item": item})
    tokens = opts.get("tokens", 100)
    response = {"output": items, "usage": {
        "input_tokens": tokens, "input_tokens_details": {"cached_tokens": opts.get("cached", 60), "cache_write_tokens": 10},
        "output_tokens": 5, "output_tokens_details": {"reasoning_tokens": 2}}}
    if "fail" in opts:
        events.append({"type": "response.failed", "response": {
            "output": [], "error": {"code": opts["fail"], "message": "it failed"}}})
    elif "incomplete" in opts:
        events.append({"type": "response.incomplete", "response": {
            **response, "incomplete_details": {"reason": opts["incomplete"]}}})
    elif not opts.get("cut"):
        events.append({"type": "response.completed", "response": response})
    out = "".join(f"event: {e['type']}\ndata: {json.dumps({**e, 'sequence_number': i})}\n\n" for i, e in enumerate(events))
    return 200, (out + "data: [DONE]\n\n").encode()


def environment(server, **more):
    home = more.pop("HOME", None) or tempfile.mkdtemp(dir=work)
    return {"PATH": os.environ["PATH"], "HOME": home, **more}


def ax(server, *args, stdin="", env=None, prompt=True):
    env = env or environment(server, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=server.url + "/v1")
    p = subprocess.run([AX, *args, *(["hi"] if prompt and not stdin else [])], cwd=ws, env=env, input=stdin,
                       capture_output=True, text=True, timeout=60)
    return p.returncode, p.stdout + p.stderr


def put(name, text):
    with open(f"{ws}/{name}", "w") as f:
        f.write(text)


def outputs(body):
    return [i for i in body["input"] if i["type"] == "function_call_output"]


def said(body):
    return [c["text"] for i in body["input"] if i["type"] == "message" and i["role"] == "user"
            for c in i["content"] if c["type"] == "input_text"]


def test_choice():
    table = [("openai", "OPENAI", "gpt-6.2-sol"), ("vercel", "AI_GATEWAY", "openai/gpt-6.2-sol"),
             ("xai", "XAI", "grok-4.7"), ("opencode", "OPENCODE", "gpt-6.2-sol")]
    for name, prefix, model in table:
        for args in ((), ("-p", name)):
            s = Server()
            code, out = ax(s, *args, env=environment(s, **{f"{prefix}_API_KEY": "KEY-" + name, f"{prefix}_BASE_URL": s.url + "/v1/"}))
            h = {k.lower(): v for k, v in s.headers[0].items()} if s.headers else {}
            body = s.bodies[0] if s.bodies else {}
            # WebSocket requests are off by default, so OpenAI only POSTs too.
            check(code == 0 and s.paths == ["/v1/responses"] and h["authorization"] == "Bearer KEY-" + name and
                  "prompt_cache_retention" not in body and "prompt_cache_options" not in body and
                  (body.get("caching") == "auto") == (name == "vercel") and ("x-session-affinity" in h) == (name == "vercel") and
                  "x-api-key" not in h and not any(k.startswith("anthropic") for k in h) and body["model"] == model and
                  ("x-opencode-session" in h) == (name == "opencode") and
                  ("prompt_cache_key" in body) == (name != "opencode") and h["user-agent"].startswith("pikachu/"),
                  f"{name} {'with -p' if args else 'by its key alone'}", out + str(h))
    s = Server()
    urls = {f"{p}_BASE_URL": s.url + "/v1" for _, p, _ in table}
    both = environment(s, OPENAI_API_KEY="a", XAI_API_KEY="b", **urls)
    code, out = ax(s, env=both)
    check(code == 1 and not s.paths and "more than one provider is set up (openai, xai)" in out, "ax never guesses between two", out)
    for extra, args in (({"PIKACHU_PROVIDER": "grok"}, ()), ({"PIKACHU_PROVIDER": "openai"}, ("-p", "xai"))):
        s.bodies.clear()
        code, out = ax(s, *args, env={**both, **extra})
        check(code == 0 and s.bodies[0]["model"] == "grok-4.7", f"unless told: {extra} {args}", out)
    code, out = ax(s, "-p", "nope", env=both)
    check(code == 1 and "unknown provider nope" in out, "an unknown provider is an error", out)
    code, out = ax(s, "-p", "vercel", env=both)
    check(code == 1 and "set AI_GATEWAY_API_KEY" in out, "so is one without a key", out)
    code, out = ax(s, env=environment(s))
    check(code == 1 and "pikachu login" in out and "XAI_API_KEY" in out, "with none, ax says how to set one up", out)
    code, out = ax(s, "login", "page", "is", "broken", prompt=False)
    check(code == 2 and "pikachu -- login" in out, "a prompt that starts with login isn't a login", out)


def test_request():
    for model, effort, want in (("gpt-x", "max", {"effort": "max"}), ("a/grok-9", "max", {"effort": "xhigh"}),
                                ("other", "low", {"effort": "low"}), ("gpt-x", "default", None)):
        s = Server()
        ax(s, "-m", model, "-e", effort)
        check(s.bodies[0].get("reasoning") == want, f"effort {effort} for {model}", str(s.bodies[0].get("reasoning")))
    s = Server()
    ax(s, "--no-thinking")
    b = s.bodies[0]
    check(b["reasoning"] == {"effort": "high"} and b["store"] is False and b["stream"] is True and
          b["include"] == ["reasoning.encrypted_content"] and b["instructions"].startswith("You are pikachu") and
          "max_output_tokens" not in b and "messages" not in b and "system" not in b, "requests are stateless", str(b)[:300])
    freeform = {"apply_patch", "exec"}  # custom tools on OpenAI's GPT-5 and later
    check(all((t["type"] == "custom" and t["format"] == {"type": "text"} and "raw text" in t["description"])
              if t["name"] in freeform and b["model"].startswith("gpt-") else
              (t["type"] == "function" and t["strict"] is False and t["parameters"]["type"] == "object")
              for t in b["tools"]) and all("eager_input_streaming" not in t for t in b["tools"]) and {t["name"] for t in b["tools"]} == {"search", "read_file", "write_file", "edit_file", "apply_patch", "bash", "process", "exec"}, "tools are converted")


def test_reasoning_summaries():
    """Asked for when a person watches (a terminal), and done without where OpenAI refuses them."""
    refusal = {"http": 400, "body": {"error": {"message": "Your organization must be verified to generate reasoning summaries.",
                                               "param": "reasoning.summary", "code": "unsupported_value"}}}
    for script, asked in ((["hello"], ["auto"]), ([refusal, [["bash", {"command": "pwd"}]], "hello"], ["auto", None, None])):
        s = Server(script)
        pid, fd = pty.fork()
        if pid == 0:
            os.chdir(ws)
            os.execve(AX, [AX, "--no-color", "hi"], environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1", TERM="xterm"))
        out = b""
        while True:
            try: data = os.read(fd, 65536)
            except OSError: break
            if not data: break
            out += data
        os.waitpid(pid, 0)
        got = [b["reasoning"].get("summary") for b in s.bodies]
        check(got == asked and b"hello" in out and (b"thinking" in out.split(b"hello")[0]) and
              (b"reasoning summaries" in out) == (len(asked) > 1), f"reasoning summaries: {asked}", str(got) + out.decode())


def test_instructions():
    # OpenAI bills top-level instructions at the full rate on every request, so for its models they go
    # first in the input, where they are cached. Everyone else gets them as instructions.
    for model, in_input in (("gpt-x", True), ("openai/gpt-x", True), ("gpt-oss-120b", False), ("a/grok-9", False),
                            ("other", False)):
        s = Server()
        ax(s, "-m", model)
        raw = s.raw[0]
        first = raw["input"][0]
        moved = "instructions" not in raw and first["role"] == "developer" and \
            first["content"][0]["text"].startswith("You are pikachu") and raw["input"][1]["role"] == "user"
        kept = raw.get("instructions", "").startswith("You are pikachu") and first["role"] == "user"
        check(moved if in_input else kept, f"instructions for {model} go in the " + ("input" if in_input else "instructions"),
              json.dumps(raw)[:300])


def test_usage():
    cmd = [["bash", {"command": "true"}]]
    s = Server([{"do": cmd, "tokens": 20000, "cached": 0}, {"do": cmd, "tokens": 21000, "cached": 20000},
                {"do": cmd, "tokens": 22000, "cached": 900}, {"do": "done", "tokens": 23000, "cached": 0}])
    env = environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1")
    code, out = ax(s, "-y", env=env)
    check(code == 0 and out.count("prompt cache missed") == 1 and "900 of 22.0k input tokens came from the cache" in out,
          "a cache miss is reported, once a turn", out)
    check("4 requests" in out, "the turn says how many requests it made", out)
    with open(f"{env['HOME']}/.pikachu/usage.jsonl") as f:
        lines = [json.loads(line) for line in f]
    check(len(lines) == 4 and lines[1]["cache_read"] == 20000 and lines[1]["input"] == 21000 - 20000 - 10 and
          all(x["ok"] and x["provider"] == "openai" and x["kind"] == "reply" and x["session"] for x in lines) and
          len({x["session"] for x in lines}) == 1, "every request's usage is logged", str(lines))
    # A model with a price in the catalog logs what its request costs at list prices: 1,000 tokens of which 400 were
    # cached and 10 written, so 590 uncached input, 400 read, 10 written (1.25x) and 5 output.
    s = Server([{"do": "done", "tokens": 1000, "cached": 400}])
    env = environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1")
    ax(s, "-y", "-m", "gpt-5.6-luna", env=env)
    with open(f"{env['HOME']}/.pikachu/usage.jsonl") as f:
        priced = [json.loads(line) for line in f][-1]
    want = (590 * 0.2 + 400 * 0.02 + 10 * 0.2 * 1.25 + 5 * 1.2) / 1e6
    check(priced.get("cost_usd") is not None and abs(priced["cost_usd"] - want) < 1e-12,
          "a priced model logs its cost at list prices", str(priced))
    s = Server(["done"])
    env = environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1")
    ax(s, "-y", "-m", "gpt-x", env=env)
    with open(f"{env['HOME']}/.pikachu/usage.jsonl") as f:
        unpriced = [json.loads(line) for line in f][-1]
    check("cost_usd" not in unpriced, "a model without a price logs no cost", str(unpriced))
    s = Server(["done"])
    env = environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1", PIKACHU_USAGE_LOG="off")
    ax(s, env=env)
    check(not os.path.exists(f"{env['HOME']}/.pikachu/usage.jsonl"), "PIKACHU_USAGE_LOG=off turns the log off")


def test_loop():
    put("a.txt", "file contents\n")
    calls = [["read_file", {"path": "a.txt"}], ["read_file", {"path": "missing.txt"}]]
    s = Server([calls, [["bash", {"command": "pwd"}]], "all done"])
    code, out = ax(s)
    first, second, third = s.bodies
    kinds = [i["type"] for i in second["input"]]
    check(code == 0 and "all done" in out and kinds == ["message", "reasoning", "function_call", "function_call",
                                                        "function_call_output", "function_call_output"], "the loop works", out + str(kinds))
    check(second["input"][1:4] == json.loads(json.dumps([
        {"type": "reasoning", "id": "rs_1", "summary": [{"type": "summary_text", "text": "thinking"}], "encrypted_content": "ENC1"},
        *({"type": "function_call", "id": f"fc_1_{i}", "call_id": f"call_1_{i}", "name": n, "arguments": json.dumps(a),
           "status": "completed"} for i, (n, a) in enumerate(calls))])), "output items are sent back unchanged", str(second["input"]))
    good, bad = outputs(second)
    check(good["call_id"] == "call_1_0" and "file contents" in good["output"] and bad["output"].startswith("[failed]\n"),
          "results are matched to calls, and failures marked", str([good, bad]))
    check(third["input"][:len(second["input"])] == second["input"] and
          all(third[k] == first[k] for k in ("instructions", "tools", "prompt_cache_key")), "earlier input never changes")
    check("in 90 (cache read 180, write 30, 60% cached) · out 15" in out and "thinking" not in out, "usage is accurate and unsolicited summaries stay hidden", out)
    code, out = ax(Server([{"do": "all at once", "whole": True}]))
    check(code == 0 and out.count("all at once") == 1, "a reply without deltas is shown", out)

    # A command's output can't write ax's tags here either.
    s = Server([[["write_file", {"path": "t.json", "content": "{"}]], "done"])
    ax(s, "-y")
    secret = re.search("<pikachu-note ([0-9a-f]{32})>", s.bodies[0]["instructions"]).group(1)
    check(f"<pikachu-note {secret}>\nt.json: [pikachu check] invalid JSON" in outputs(s.bodies[1])[0]["output"], "notes are tagged")


def test_images():
    server = f"""
import json, sys
for line in sys.stdin:
    m = json.loads(line)
    if "id" not in m: continue
    r = {{"jsonrpc": "2.0", "id": m["id"]}}
    if m["method"] == "initialize": r["result"] = {{"protocolVersion": "2025-11-25", "capabilities": {{"tools": {{}}}}}}
    elif m["method"] == "tools/list": r["result"] = {{"tools": [{{"name": "shot", "inputSchema": {{"type": "object"}}}}]}}
    elif m["method"] == "tools/call": r["result"] = {{"content": [{{"type": "text", "text": "here"}}, {{"type": "image", "mimeType": "image/png", "data": "{PNG}"}}]}}
    else: r["error"] = {{"code": -32601, "message": "no"}}
    print(json.dumps(r), flush=True)
"""
    s = Server([[["mcp__m__shot", {}], ["read_file", {"path": "a.txt"}]], "done"])
    env = environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1")
    os.makedirs(env["HOME"] + "/.pikachu")
    with open(env["HOME"] + "/.pikachu/mcp.json", "w") as f:
        json.dump({"mcpServers": {"m": {"command": sys.executable, "args": ["-c", server]}}}, f)
    code, out = ax(s, "-y", env=env)
    tail = s.bodies[1]["input"][-3:]
    check(code == 0 and [i["type"] for i in tail] == ["function_call_output", "function_call_output", "message"] and
          tail[0]["output"].startswith("here\n[image") and tail[2]["content"][1] ==
          {"type": "input_image", "image_url": "data:image/png;base64," + PNG}, "images follow all the results", str(tail)[:600])


def test_failures():
    s = Server([{"do": [["bash", {"command": "touch cut.txt"}]], "cut": True}, "whole"])
    code, out = ax(s, "-y")
    check(code == 0 and len(s.bodies) == 2 and s.bodies[0] == s.bodies[1] and "ignore it" in out and
          not os.path.exists(f"{ws}/cut.txt"), "a reply that is cut off is requested again", out)
    s = Server([{"do": "", "fail": "server_error"}, "fine"])
    code, out = ax(s)
    check(code == 0 and len(s.bodies) == 2, "so is one that fails partway", out)
    for step in ({"http": 429, "body": {"error": {"code": "insufficient_quota", "message": "pay up"}}},
                 {"do": "", "fail": "subscription_sharing_usage_limit_exceeded"}, {"do": "", "fail": "bio_policy"},
                 {"http": 403, "body": {"detail": "not here"}}, {"http": 401, "body": {"code": "bad", "error": "wrong key"}}):
        s = Server([step, "no"])
        code, out = ax(s)
        want = "pay up" if step.get("http") == 429 else "not here" if step.get("http") == 403 else \
            "bad" if "http" in step else step["fail"]
        check(code == 1 and len(s.bodies) == 1 and want in out, f"but not {want}", out)
    for reason, raw in (("max_output_tokens", '{"command": "touch cut.t'), ("something", "{}")):
        s = Server([{"incomplete": reason, "do": "half"}])
        code, out = ax(s)
        check(code == 1, f"stopping at {reason} exits 1", out)
    s = Server([{"incomplete": "max_output_tokens", "do": [["bash", {}]], "raw": '{"command": "touch cut.t'}, "done"])
    code, out = ax(s, "-y")
    call = [i for i in s.bodies[1]["input"] if i["type"] == "function_call"][0]
    check("Not run" in outputs(s.bodies[1])[0]["output"] and call["arguments"] == "{}", "a truncated call doesn't run", str(call))
    s = Server([{"incomplete": "something", "do": [["bash", {"command": "touch odd.txt"}]]}, "done"])
    ax(s, "-y")
    check("Not run" in outputs(s.bodies[1])[0]["output"] and not os.path.exists(f"{ws}/odd.txt"),
          "nor does one in a reply that is incomplete for another reason", str(outputs(s.bodies[1])))
    s = Server([{"do": "I can't help", "refuse": True}, "ok"])
    code, out = ax(s, stdin="BAD\nnext\n")
    check("I can't help" in out and "declined" in out and "BAD" not in str(s.bodies[1]["input"]), "refusals are removed", out)
    s = Server([lambda b, h: {"http": 400, "body": {"error": {"message": "bad input", "param": "input[3]"}}}
                if "file contents" in str(b["input"]) else "recovered"])
    s.script = [[["read_file", {"path": "a.txt"}]]] + [s.script[0]] * 3
    code, out = ax(s)
    check(code == 0 and "recovered" in out and "didn't accept its result" in outputs(s.bodies[-1])[0]["output"],
          "a rejected result is replaced", out)


def test_compaction():
    read = [["read_file", {"path": "a.txt"}]]
    s = Server([read, {"tokens": 160000, "do": read}, {"tokens": 100, "do": [["write_file", {"path": "a.txt", "content": "x"}]]}, "done"])
    code, out = ax(s, "-y")
    asked, kept = s.summaries[0], s.bodies[2]["input"]
    check(code == 0 and len(s.summaries) == 1 and asked["input"][:-1] == s.bodies[1]["input"] and
          asked["instructions"] == s.bodies[0]["instructions"] and asked["tools"] == s.bodies[0]["tools"],
          "the summary covers exactly an earlier request", out)
    secret = re.search("<pikachu-note ([0-9a-f]{32})>", s.bodies[0]["instructions"]).group(1)
    check([i["type"] for i in kept] == ["message", "reasoning", "function_call", "function_call_output"] and
          kept[0]["content"][0]["text"].startswith(f"<pikachu-note {secret}>") and "THE SUMMARY" in kept[0]["content"][0]["text"] and
          kept[1]["encrypted_content"] == "ENC2", "and the latest reply is kept", str(kept))
    check("THE SUMMARY" not in out and "context compacted" in out, "the summary isn't shown as a reply", out)
    check("Not written" in outputs(s.bodies[3])[-1]["output"], "files must be read again before replacing them")
    for too_long in ({"do": "", "fail": "context_length_exceeded"},
                     {"http": 400, "body": {"error": {"code": "context_length_exceeded", "message": "too big"}}}):
        step = lambda b, h: "done" if "THE SUMMARY" in str(b["input"]) else too_long
        s = Server([read, read, step])
        code, out = ax(s)
        check(code == 0 and len(s.summaries) == 1 and "just summarized" in outputs(s.bodies[-1])[-1]["output"],
              f"a conversation that gets too long is compacted ({'HTTP' if 'http' in too_long else 'stream'} error)", out)
    s = Server(["one", "two", "three"])
    code, out = ax(s, stdin="a\n/compact\nb\n/compact\nc\n")
    check(len(s.summaries) == 2 and "THE SUMMARY" in str(s.summaries[1]["input"]) and
          str(s.bodies[2]["input"]).count("THE SUMMARY") == 1 and said(s.bodies[2])[-1] == "c", "/compact works, twice", out)


def test_window():
    # A smaller context window than 150K moves automatic compaction to 85% of it.
    read = [["read_file", {"path": "a.txt"}]]
    for window, want in (("100000", 1), (None, 0)):
        s = Server([read, {"tokens": 90000, "do": read}, "done"])
        env = environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1", **({"PIKACHU_CONTEXT_WINDOW": window} if window else {}))
        code, out = ax(s, env=env)
        check(code == 0 and len(s.summaries) == want, f"90K tokens with a window of {window or 'unknown'}: {want} summaries", out)
    s = Server()
    code, out = ax(s, env=environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1", PIKACHU_CONTEXT_WINDOW="big"))
    check(code == 2 and "PIKACHU_CONTEXT_WINDOW" in out and not s.bodies, "a window that isn't a number is an error", out)

    # One that a "too long" error states is used from then on, so it isn't hit again.
    too_long = {"http": 400, "body": {"error": {"code": "context_length_exceeded",
                                                "message": "This model's maximum context length is 100000 tokens."}}}
    first = [True]

    def step(b, h):
        if first[0] and len(s.bodies) == 3:
            first[0] = False
            return too_long
        return {"tokens": 90000, "do": read} if len(s.bodies) < 6 else "done"
    s = Server([read, read, step])
    code, out = ax(s)
    check(code == 0 and len(s.summaries) >= 2, "a window stated in an error is learned", out)


def test_retention():
    # PIKACHU_CACHE_RETENTION picks the lifetime, and the catalog says how each model asks for it.
    def body(retention, *args, provider="OPENAI"):
        s = Server()
        env = environment(s, **{f"{provider}_API_KEY": "KEY", f"{provider}_BASE_URL": s.url + "/v1"})
        if retention:
            env["PIKACHU_CACHE_RETENTION"] = retention
        code, out = ax(s, *args, env=env)
        check(code == 0, f"runs with {retention} {args}", out)
        return s.bodies[0], {k.lower(): v for k, v in s.headers[0].items()}
    b, _ = body("long")
    check(b.get("prompt_cache_options") == {"ttl": "12h"} and "prompt_cache_retention" not in b,
          "GPT-5.6 and later: a 12-hour lifetime through prompt_cache_options", str(b.get("prompt_cache_options")))
    b, _ = body("long", "-m", "gpt-5.2")
    check(b.get("prompt_cache_retention") == "24h" and "prompt_cache_options" not in b, "earlier models: 24 hours", str(b)[:200])
    b, _ = body("none")
    check(b.get("prompt_cache_options") == {"mode": "explicit"} and "prompt_cache_key" not in b, "none caches nothing", str(b)[:200])
    b, _ = body("long", provider="XAI")
    check("prompt_cache_retention" not in b and "prompt_cache_options" not in b and "prompt_cache_key" in b,
          "xAI has no lifetime to ask for", str(b)[:200])
    b, h = body("long", "-m", "anthropic/claude-opus-5.5", provider="AI_GATEWAY")
    check(b.get("caching") == "auto" and b.get("cache_ttl") == "1h" and h.get("x-session-affinity") == b["prompt_cache_key"],
          "Claude through Vercel: the gateway adds Anthropic's markers, for an hour", str(b)[:200])
    s = Server()
    code, out = ax(s, env=environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1", PIKACHU_CACHE_RETENTION="forever"))
    check(code == 2 and "PIKACHU_CACHE_RETENTION" in out, "an unknown retention is an error", out)

    # Not every model takes the long lifetime. Then it's left out, and the request goes on.
    s = Server([lambda b, h: {"http": 400, "body": {"error": {"message": "Unsupported parameter: 'prompt_cache_options.ttl'",
                                                               "param": "prompt_cache_options"}}}
                if "prompt_cache_options" in b else "fine"])
    env = environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1", PIKACHU_CACHE_RETENTION="long")
    code, out = ax(s, stdin="a\nb\n", env=env)
    check(code == 0 and "fine" in out and len(s.bodies) == 3 and "prompt_cache_options" not in s.bodies[2] and
          out.count("long prompt cache lifetime") == 1, "a refused lifetime is dropped once", out)

    refused = {"http": 400, "body": {"error": {"message": "unsupported ttl"}}}
    s = Server([refused, refused, "unexpected third attempt"])
    env = environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1", PIKACHU_CACHE_RETENTION="long")
    code, out = ax(s, env=env)
    check(code != 0 and len(s.bodies) == 2 and out.count("long prompt cache lifetime") == 1,
          "a second ttl rejection terminates the request", out)


def test_effort_updates():
    # Where the model takes effort changes in the conversation, they go there, and the request keeps its effort.
    s = Server(["one", "two", "three"])
    env = environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1", HOME=tempfile.mkdtemp(dir=work))
    ax(s, "-e", "high", env=env)
    code, out = ax(s, "-c", "-e", "low", env=env)
    first, second = s.bodies
    n = len(first["input"])
    updates = [i for i in second["input"] if i["type"] == "configuration_update"]
    check(code == 0 and second["reasoning"]["effort"] == "high" and json.dumps(second["input"][:n]) == json.dumps(first["input"]) and
          updates == [{"type": "configuration_update", "reasoning": {"effort": "low"}}] and
          second["input"][-2]["type"] == "configuration_update" and second["input"][-1]["role"] == "user" and
          "can't reuse the prompt cache" not in out,
          "a lower effort is a configuration_update before the prompt", out + json.dumps(second["input"][n:])[:400])
    code, out = ax(s, "-c", "-e", "low", env=env)
    check(code == 0 and s.bodies[2]["reasoning"]["effort"] == "high" and
          json.dumps(s.bodies[2]["input"][:len(second["input"])]) == json.dumps(second["input"]) and
          sum(i["type"] == "configuration_update" for i in s.bodies[2]["input"]) == 1,
          "and stays where it is, without another one", out)
    s = Server(["one", "two"])
    env = environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1", HOME=tempfile.mkdtemp(dir=work))
    ax(s, "-m", "gpt-5.2", "-e", "high", env=env)
    code, out = ax(s, "-c", "-m", "gpt-5.2", "-e", "low", env=env)
    check(code == 0 and s.bodies[1]["reasoning"]["effort"] == "low" and
          not any(i["type"] == "configuration_update" for i in s.bodies[1]["input"]),
          "other models get the new effort on the request", out)


def test_resume():
    put("a.txt", "file contents\n")
    calls = [["read_file", {"path": "a.txt"}], ["bash", {"command": "pwd"}]]
    s = Server([calls, "FIRST", calls, "SECOND", "THIRD", "FOURTH"])
    env = environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1", HOME=tempfile.mkdtemp(dir=work))
    ax(s, "-m", "gpt-x", env=env)
    code, out = ax(s, "-c", env={**env, "ANTHROPIC_API_KEY": "other"})
    old, new = s.bodies[1], s.bodies[2]
    n = len(old["input"])
    check(code == 0 and json.dumps(new["input"][:n]) == json.dumps(old["input"]) and "ENC2" in json.dumps(new["input"][n:]) and
          all(json.dumps(old[k]) == json.dumps(new[k]) for k in ("instructions", "tools", "model", "prompt_cache_key", "reasoning")),
          "resuming sends the same request, with its encrypted reasoning", out + str(new)[:500])
    check("has been resumed" in str(said(new)), "and a note", str(said(new)))
    code, out = ax(s, "-c", "-m", "gpt-y", env=env)
    check(code == 0 and "ENC" not in json.dumps(s.bodies[4]) and s.bodies[4]["model"] == "gpt-y",
          "another model doesn't get it", out)
    code, out = ax(s, "-c", stdin="/compact\n", env=env)
    code, out = ax(s, "-c", env=env)
    last = said(s.bodies[-1])
    check(code == 0 and len(s.summaries) == 1 and "THE SUMMARY" in last[0] and "file contents" not in str(s.bodies[-1]),
          "a summary is restored", out + str(last))
    code, out = ax(s, "-c", "-p", "xai", env={**env, "XAI_API_KEY": "x", "XAI_BASE_URL": s.url + "/v1"})
    check(code == 1 and "can't be continued with xai" in out, "a session stays with its provider", out)

    sid = re.search("([0-9]{8}-[0-9]{6}-[0-9a-f]{8})", ax(s, "sessions", env=env, prompt=False)[1]).group(1)
    code, out = ax(s, "--session", sid, "--fork", "--at", "1", env=env)
    fork = s.bodies[-1]
    check(code == 0 and json.dumps(fork["input"][:n]) == json.dumps(old["input"]) and "ENC2" in json.dumps(fork["input"][n:]) and
          "THE SUMMARY" not in str(fork) and all(json.dumps(old[k]) == json.dumps(fork[k]) for k in ("instructions", "tools", "model")),
          "a fork from before a summary has the original items", out + str(fork)[:500])
    x = Server()
    code, out = ax(x, "-p", "xai", "--attach", sid, env={**env, "XAI_API_KEY": "x", "XAI_BASE_URL": x.url + "/v1"})
    check(code == 0 and "it was with openai, and will be sent to xai" in out and "FIRST" in str(said(x.bodies[0])) and
          "ENC" not in str(x.bodies[0]), "a chat can be attached for another provider, and ax says so", out)


def test_models():
    def listing(headers, form):
        return 200, {"object": "list", "data": [
            {"id": "good", "type": "language", "tags": ["tool-use"]}, {"id": "no-tools", "type": "language", "tags": []},
            {"id": "picture", "type": "image"}, {"id": "plain"}, {"id": "odd\x1b[8m"},
            {"id": "openai-style", "type": "model"},
            {"id": "other", "type": "chat", "recommended_api": "messages", "api": {"messages": {}}}]}

    s = Server(routes={"/v1/models": listing})
    code, out = ax(s, "models", "-p", "vercel", prompt=False, env=environment(s, AI_GATEWAY_BASE_URL=s.url + "/v1"))
    check(code == 0 and out.splitlines() == ["good", "plain", "odd\\x1b[8m", "openai-style", "other  (translated from messages)"],
          "ax models lists models that can be used", out)
    code, out = ax(s, "models", "-p", "openai", prompt=False, env=environment(s))
    check(code == 1 and "set OPENAI_API_KEY" in out, "and needs a key where the provider does", out)


def test_acp():
    """A model change mid-session, and a provider that isn't set up."""
    s = Server([{"do": [["read_file", {"path": "a.txt"}]], "tokens": 20000, "cached": 0},
                {"do": "one", "tokens": 21000, "cached": 20000}, {"do": "two", "tokens": 22000, "cached": 0}])
    said = []  # what the agent showed the user

    def session(env, args, work_on):
        p = subprocess.Popen([AX, *args, "acp"], env={**env, "SHELL": "/bin/sh"}, stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, text=True, bufsize=1)

        def call(i, method, params):
            p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": i, "method": method, "params": params}) + "\n")
            for line in p.stdout:
                m = json.loads(line)
                if m.get("id") == i:
                    return m
                content = m.get("params", {}).get("update", {}).get("content")
                if isinstance(content, dict):
                    said.append(content.get("text", ""))
        try:
            return work_on(call)
        finally:
            p.stdin.close()
            p.wait(timeout=5)

    def talk(call):
        new = call(1, "session/new", {"cwd": ws, "mcpServers": []})["result"]
        sid, hi = new["sessionId"], [{"type": "text", "text": "hi"}]
        first = call(2, "session/prompt", {"sessionId": sid, "prompt": hi})["result"]
        call(3, "session/set_config_option", {"sessionId": sid, "configId": "model", "value": "gpt-6.2-astra"})
        call(4, "session/prompt", {"sessionId": sid, "prompt": hi})
        return [o["value"] for o in new["configOptions"][0]["options"]], first

    options, first = session(environment(s, OPENAI_API_KEY="KEY", OPENAI_BASE_URL=s.url + "/v1"), [], talk)
    check(first.get("usage") == {"inputTokens": 41000, "outputTokens": 10, "cachedReadTokens": 20000,
                                 "cachedWriteTokens": 20, "totalTokens": 41010}, "a prompt's response has its usage", str(first))
    text = "".join(said)
    check("the model changed, so the next request can't reuse the prompt cache" in text and "prompt cache missed" not in text,
          "changing the model warns about the cache, instead of reporting a miss", text)
    last = s.bodies[-1]
    check(options == ["gpt-6.2-sol", "gpt-6.2-astra"], "ACP offers the provider's models", str(options))
    check(last["model"] == "gpt-6.2-astra" and not any(i["type"] == "reasoning" or "id" in i for i in last["input"]) and
          [i["call_id"] for i in last["input"] if "call_id" in i] == ["call_1_0"] * 2 and
          any(i.get("phase") == "final_answer" for i in last["input"]),
          "another model's reasoning is left out, and the rest is kept", str(last["input"]))
    error = session(environment(s), ["-p", "xai"], lambda call: call(1, "session/new", {"cwd": ws, "mcpServers": []}))["error"]
    check(error["code"] == -32000 and "XAI_API_KEY" in error["message"], "ACP says what is missing", str(error))

    # A key from the editor must not go to an address, or lose out to a provider, from the shell's startup files.
    other, editor = Server(), Server()
    env = environment(s, XAI_API_KEY="EDITOR", XAI_BASE_URL=editor.url + "/v1")
    for name in (".profile", ".bash_profile"):
        with open(f"{env['HOME']}/{name}", "w") as f:
            f.write(f"export OPENAI_API_KEY=x OPENAI_BASE_URL={other.url}/v1 ANTHROPIC_API_KEY=y ANTHROPIC_BASE_URL={other.url} "
                    "PIKACHU_PROVIDER=openai\n")

    def one(call):
        sid = call(1, "session/new", {"cwd": ws, "mcpServers": []})["result"]["sessionId"]
        call(2, "session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": "hi"}]})

    session({**env, "SHELL": "/bin/bash"}, [], one)
    check(not other.paths and editor.headers[0]["authorization"] == "Bearer EDITOR", "the editor's provider wins", str(other.paths))


class ChatGpt:
    """OpenAI's side of "Sign in with ChatGPT", and the user's browser."""

    def __init__(self, script=("done",)):
        self.claims, self.scope, self.lifetime = {}, "openid profile email offline_access resource.invoke chatgpt.tokens.use.direct", 3600
        self.authorized, self.tokens, self.revoked, self.n, self.refresh_error = None, [], [], 0, None
        self.valid = None
        self.server = Server(script, {
            "/api/accounts/oauth/token": self.token, "/api/accounts/oauth/revoke": self.revoke,
            "/.well-known/jwks.json": lambda h, f: (200, {"keys": [{"kty": "RSA", "kid": "other", "n": b64(b"\xff" * 256), "e": "AQAB"}, JWK]}),
            "/v1/models": lambda h, f: (200, {"models": [{"slug": "shown", "visibility": "list"}, {"slug": "hidden", "visibility": "hide"}]})})
        self.env = environment(self.server, PIKACHU_TEST_CHATGPT=self.server.url)
        self.file = self.env["HOME"] + "/.pikachu/chatgpt.json"

    def saved(self):
        with open(self.file) as f:
            return json.load(f)

    def edit(self, **session):
        data = self.saved()
        data["session"].update(session)
        with open(self.file, "w") as f:
            json.dump(data, f)

    def token(self, headers, form):
        self.tokens.append(form)
        if form["grant_type"] == "refresh_token":
            if self.refresh_error:
                return self.refresh_error
            if form["refresh_token"] != f"refresh{self.n}":
                return 400, {"error": "refresh_token_reused"}
        else:
            a = self.authorized
            if form["redirect_uri"] != a["redirect_uri"] or b64(hashlib.sha256(form["code_verifier"].encode()).digest()) != a["code_challenge"]:
                return 400, {"error": "invalid_grant"}
        self.n += 1
        self.valid = f"access{self.n}"
        out = {"access_token": self.valid, "refresh_token": f"refresh{self.n}", "token_type": "Bearer",
               "expires_in": self.lifetime, "scope": self.scope}
        if form["grant_type"] != "refresh_token":
            claims = {"iss": self.server.url, "aud": form["client_id"], "sub": "user-1", "email": "me@example.com",
                      "nonce": self.authorized["nonce"], "exp": int(time.time()) + 600, **self.claims}
            out["id_token"] = sign(claims)
        return 200, out

    def revoke(self, headers, form):
        self.revoked.append(form)
        return 200, None

    def login(self, back=None, before=None, interrupt=False, args=("login",)):
        p = subprocess.Popen([AX, *args], cwd=ws, env=self.env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True)
        p.stdout.readline()
        url = p.stdout.readline().strip()
        self.authorized = a = dict(urllib.parse.parse_qsl(urllib.parse.urlsplit(url).query))
        self.authorize_url = url
        if interrupt:
            p.send_signal(signal.SIGINT)
        else:
            if before:
                before(a)
            query = {"code": "C0DE", "state": a["state"], "scope": self.scope}
            if a["client_id"] == "dynamic_agent_client":
                query["client_id"] = "oaiapp_1"
            query = back(query) if back else query
            self.page = urllib.request.urlopen(a["redirect_uri"] + "?" + urllib.parse.urlencode(query), timeout=5).read().decode()
        out = p.communicate(timeout=30)[0]
        return p.returncode, out


def sign(claims, alg="RS256"):
    text = b64(json.dumps({"alg": alg, "kid": "k1"}).encode()) + "." + b64(json.dumps(claims).encode())
    sig = subprocess.run(["openssl", "dgst", "-sha256", "-sign", KEY], input=text.encode(), capture_output=True, check=True).stdout
    return text + "." + b64(sig)


def make_key():
    global KEY, JWK
    KEY = os.path.join(work, "key.pem")
    subprocess.run(["openssl", "genrsa", "-out", KEY, "2048"], capture_output=True, check=True)
    n = subprocess.run(["openssl", "rsa", "-in", KEY, "-noout", "-modulus"], capture_output=True, text=True, check=True).stdout
    JWK = {"kty": "RSA", "use": "sig", "kid": "k1", "alg": "RS256", "n": b64(bytes.fromhex(n.strip().split("=")[1])), "e": "AQAB"}


def test_acp_login():
    """Signing in from an editor, as the gx app does: in its terminal, while `pikachu acp` goes on running."""
    c = ChatGpt()
    terminal = {"protocolVersion": 1, "clientCapabilities": {"auth": {"terminal": True}}}

    def start(args=(), **env):
        return subprocess.Popen([AX, *args, "acp"], cwd=ws, env={**c.env, "SHELL": "/bin/sh", **env}, stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, text=True, bufsize=1)

    def call(p, i, method, params):
        p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": i, "method": method, "params": params}) + "\n")
        for line in p.stdout:
            m = json.loads(line)
            if m.get("id") == i:
                return m

    def offered(params, *args, **env):
        p = start(args, **env)
        out = call(p, 1, "initialize", params)["result"]["authMethods"]
        p.stdin.close()
        p.wait(timeout=5)
        return out

    check(offered({"protocolVersion": 1}) == [] and offered(terminal, "-p", "xai") == [] and offered(terminal, PIKACHU_PROVIDER="openai") == [],
          "ACP only offers signing in if it can work")
    check(len(offered(terminal, "-p", "codex")) == 1, "also if ChatGPT is chosen")
    p = start()
    [method] = call(p, 1, "initialize", terminal)["result"]["authMethods"]
    error = call(p, 2, "session/new", {"cwd": ws, "mcpServers": []})["error"]
    check(method["type"] == "terminal" and method["args"] == ["login"] and error["code"] == -32000, "ACP offers to sign in", str(error))
    code, out = c.login(args=("acp", *method["args"]))
    check(code == 0 and "Signed in to ChatGPT" in out, "what it says to run signs in", out)
    sid = call(p, 3, "session/new", {"cwd": ws, "mcpServers": []})["result"]["sessionId"]
    reply = call(p, 4, "session/prompt", {"sessionId": sid, "prompt": [{"type": "text", "text": "hi"}]})
    check(reply["result"]["stopReason"] == "end_turn" and c.server.headers[-1]["authorization"] == "Bearer access1",
          "and then the same process works, without a restart", str(reply))
    p.stdin.close()
    p.wait(timeout=5)
def test_login():
    c = ChatGpt([[('read_file', {'path': 'cache-fixture.txt'})], 'done'])
    put('cache-fixture.txt', 'Mock tool result\n')

    def stray(a):  # other things that connect to the port
        for path in ("/favicon.ico", "/auth/callback?code=x&state=wrong", "/callback?state=" + a["state"]):
            try:
                urllib.request.urlopen(urllib.parse.urljoin(a["redirect_uri"], path), timeout=5)
                raise SystemExit("FAIL: a stray request was accepted: " + path)
            except urllib.error.HTTPError as e:
                check(e.code == 404, f"ignored: {path.split('&')[0][:30]}")

    code, out = c.login(before=stray)
    a, first = c.authorized, c.saved()
    check(code == 0 and "Signed in to ChatGPT as me@example.com" in out and "go back to pikachu" in c.page, "signing in", out)
    check(c.authorize_url.startswith(c.server.url + "/api/accounts/authorize?") and a["client_id"] == "dynamic_agent_client" and
          a["agent_name_hint"] == "pikachu" and re.fullmatch("urn:uuid:[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}",
                                                        a["ext_agent_host_id"]) and a["response_type"] == "code" and
          re.fullmatch(r"http://127\.0\.0\.1:\d+/auth/callback", a["redirect_uri"]) and a["code_challenge_method"] == "S256" and
          a["resource"] == "https://api.openai.com/v1" and "chatgpt.tokens.use.direct" in a["scope"].split() and
          "prompt" not in a, "the request follows the docs", str(a))
    check(c.tokens[0]["client_id"] == "oaiapp_1" and "client_secret" not in c.tokens[0], "the issued client ID is used")
    check(stat.S_IMODE(os.stat(c.file).st_mode) == 0o600 and stat.S_IMODE(os.stat(os.path.dirname(c.file)).st_mode) == 0o700,
          "only the user can read the session")
    check("access1" not in out and "refresh1" not in out, "tokens aren't printed", out)

    code, out = ax(c.server, env=c.env)
    b = c.server.bodies[0]
    unsupported = {"max_output_tokens", "metadata", "temperature", "top_p", "truncation", "user", "previous_response_id",
                   "prompt_cache_retention", "safety_identifier", "background", "conversation"}
    check(code == 0 and c.server.headers[0]["authorization"] == "Bearer access1" and b["store"] is False and not unsupported & set(b),
          "the plan is used, without fields it doesn't support", out + str(list(b)))
    key = b["prompt_cache_key"]
    check(len(c.server.bodies) == 2 and bool(key) and all(
        body.get("prompt_cache_key") == key and headers.get("session-id") == key and headers.get("x-client-request-id") == key
        for body, headers in zip(c.server.bodies, c.server.headers)
    ), "the ChatGPT plan reuses the cache key and session headers across tool calls")
    code, out = ax(c.server, env={**c.env, "PIKACHU_CACHE_RETENTION": "none"})
    check(code == 0 and "prompt_cache_key" not in c.server.bodies[-1] and
          not {"session-id", "x-client-request-id"} & set(c.server.headers[-1]),
          "the ChatGPT plan omits the cache key and session headers when caching is off", out)
    code, out = ax(c.server, "models", "-p", "codex", prompt=False, env=c.env)
    check(code == 0 and out == "shown\n", "ax models lists the plan's models", out)

    c.login()
    again = c.authorized
    check(again["client_id"] == "oaiapp_1" and again["ext_agent_host_id"] == a["ext_agent_host_id"] and
          "agent_name_hint" not in again and again["state"] != a["state"] and again["nonce"] != a["nonce"] and
          again["code_challenge"] != a["code_challenge"], "signing in again doesn't register ax again", str(again))
    code, out = ax(c.server, "logout", prompt=False, env=c.env)
    saved = c.saved()
    check(code == 0 and c.revoked[-1] == {"token": "refresh2", "token_type_hint": "refresh_token", "client_id": "oaiapp_1"} and
          not saved["session"] and "refresh2" not in json.dumps(saved) and saved["client_id"] == "oaiapp_1" and
          saved["host_id"] == first["host_id"], "signing out revokes the session", out + str(saved))
    code, out = ax(c.server, "-p", "chatgpt", env=c.env)
    check(code == 1 and "run `pikachu login`" in out, "and ax says to sign in", out)


def test_login_refused():
    def refused(what, want, c, **kw):
        code, out = c.login(**kw)
        session = c.saved().get("session") if os.path.exists(c.file) else None
        check(code == 1 and want in out and not session, what, out + str(session))
        return c

    c = refused("declining in the browser", "declined", ChatGpt(), back=lambda q: {"error": "access_denied", "state": q["state"]})
    check(not c.tokens, "no code is exchanged then")
    refused("a registration without a client ID", "wasn't completed", ChatGpt(), back=lambda q: {"code": "C", "state": q["state"]})
    for claims in ({"iss": "https://evil.example"}, {"aud": "someone-else"}, {"nonce": "old"}, {"exp": 1}, {"sub": ""}):
        c = ChatGpt()
        c.claims = claims
        refused(f"an ID token with the wrong {list(claims)[0]}", "isn't for this sign-in", c)
        check(c.revoked, "its session is revoked")
    real = globals()["sign"]
    tricks = {"a changed ID token": lambda t: t.split(".")[0] + "." + b64(json.dumps(
                  {**json.loads(base64.urlsafe_b64decode(t.split(".")[1] + "==")), "email": "x@example.com"}).encode()) + "." + t.split(".")[2],
              "no signature": lambda t: ".".join(t.split(".")[:2]) + ".",
              "alg none": lambda t: b64(b'{"alg":"none","kid":"k1"}') + "." + t.split(".")[1] + ".",
              "an unknown key": lambda t: b64(b'{"alg":"RS256","kid":"other"}') + "." + ".".join(t.split(".")[1:])}
    for what, change in tricks.items():
        globals()["sign"] = lambda claims, change=change: change(real(claims))
        try:
            refused(what, "signature isn't valid", ChatGpt())
        finally:
            globals()["sign"] = real

    c = ChatGpt()
    c.scope = "openid profile email offline_access resource.invoke"
    refused("signing in without allowing plan use", "didn't let pikachu use your ChatGPT plan", c)
    check(c.revoked and c.saved()["client_id"] == "oaiapp_1", "its tokens are revoked, and the registration kept")
    c.scope += " chatgpt.tokens.use.direct"
    code, out = c.login()
    check(code == 0 and c.authorized["prompt"] == "consent", "the next sign-in asks for it again", out)
    code, out = c.login(back=lambda q: {**q, "client_id": "oaiapp_2"})
    check(code == 1 and "different registration" in out and c.saved()["session"]["access_token"] == "access2",
          "a reply for another registration is refused, and the old session kept", out)
    code, out = ChatGpt().login(interrupt=True)
    check(code == 130, "Ctrl-C cancels signing in", out)


def test_refresh():
    c = ChatGpt()
    c.login()
    c.edit(expires_at=time.time() + 60)
    with_lock = [subprocess.Popen([AX, "hi"], cwd=ws, env=c.env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, text=True) for _ in range(4)]
    outs = [p.communicate(timeout=30)[0] for p in with_lock]
    check(all(p.returncode == 0 for p in with_lock) and len(c.tokens) == 2 and
          all(h["authorization"] == "Bearer access2" for h in c.server.headers), "four at once refresh only once", str(outs))
    check(c.tokens[1] == {"grant_type": "refresh_token", "client_id": "oaiapp_1", "refresh_token": "refresh1",
                          "resource": "https://api.openai.com/v1"} and c.saved()["session"]["refresh_token"] == "refresh2" and
          stat.S_IMODE(os.stat(c.file).st_mode) == 0o600, "and the new refresh token is saved", str(c.tokens))

    c.server.script = [lambda b, h: "ok" if h["authorization"] == "Bearer " + c.valid else
                       {"http": 401, "body": {"error": {"code": "subscription_sharing_invalid_user", "message": "no"}}}]
    c.valid = "gone"
    code, out = ax(c.server, env=c.env)
    check(code == 0 and len(c.tokens) == 3, "a rejected token is replaced", out)
    before = len(c.server.bodies)
    c.server.script = [{"http": 401, "body": {"error": {"message": "still no"}}}]
    code, out = ax(c.server, env=c.env)
    check(code == 1 and len(c.server.bodies) == before + 2 and "still no" in out, "but only once", out)

    c.server.script = ["ok"]
    c.refresh_error = (503, {})
    c.edit(expires_at=time.time() + 60)
    code, out = ax(c.server, env=c.env)
    check(code == 0, "a token that still works is used if it can't be refreshed", out)
    c.edit(expires_at=time.time() - 60)
    code, out = ax(c.server, env=c.env)
    check(code == 1 and "couldn't refresh" in out and c.saved()["session"], "one that has expired isn't, but the session is kept", out)
    c.refresh_error = (400, {"error": "invalid_grant"})
    code, out = ax(c.server, env=c.env)
    check(code == 1 and "sign in again" in out and not c.saved()["session"] and c.saved()["client_id"] == "oaiapp_1",
          "a session that has ended is removed", out)


with tempfile.TemporaryDirectory() as work:
    work = os.path.realpath(work)
    ws = os.path.join(work, "ws")
    os.makedirs(ws)
    tests = [test_choice, test_request, test_reasoning_summaries, test_instructions, test_usage, test_loop, test_images, test_failures, test_compaction, test_window, test_retention, test_effort_updates, test_resume, test_models, test_acp]
    if shutil.which("openssl"):
        make_key()
        tests += [test_acp_login, test_login, test_login_refused, test_refresh]
    else:
        print("skipped: the sign-in tests need openssl")
    for test in tests:
        test()
print("all provider tests passed")
