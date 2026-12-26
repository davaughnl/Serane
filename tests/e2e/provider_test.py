"""End-to-end checks of ax with providers other than Anthropic, against mock servers. argv: ax binary."""
import base64, hashlib, http.server, json, os, pty, re, shutil, signal, stat, subprocess, sys, tempfile, threading, time
import urllib.error, urllib.parse, urllib.request

from terminal_test import check
from mock_http import QuietHandler

AX = os.path.abspath(sys.argv[1])
PNG = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg=="
# name, the prefix of its variables, its default model
PROVIDERS = [("openai", "OPENAI", "gpt-6.2-sol"), ("vercel", "AI_GATEWAY", "openai/gpt-6.2-sol"),
             ("xai", "XAI", "grok-4.7"), ("opencode", "OPENCODE", "gpt-6.2-sol")]


def b64(data):
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode()


# ---- what the mock model says ----

def bash(command):
    return [["bash", {"command": command}]]


def read(path="a.txt"):
    return [["read_file", {"path": path}]]


def write(path, content):
    return [["write_file", {"path": path, "content": content}]]


def http_error(status, **error):
    return {"http": status, "body": {"error": error}}


def output_items(step, opts, n):
    items = [{"type": "reasoning", "id": f"rs_{n}", "summary": [{"type": "summary_text", "text": "thinking"}],
              "encrypted_content": f"ENC{n}"}]
    if isinstance(step, str):
        part = {"type": "refusal", "refusal": step} if opts.get("refuse") else {
            "type": "output_text", "text": step, "annotations": []}
        return items + [{"type": "message", "id": f"msg_{n}", "role": "assistant", "status": "completed",
                         "phase": "final_answer", "content": [part]}]
    return items + [{"type": "function_call", "id": f"fc_{n}_{i}", "call_id": f"call_{n}_{i}", "name": name,
                     "arguments": opts.get("raw", json.dumps(arg)), "status": "completed"}
                    for i, (name, arg) in enumerate(step)]


def item_events(index, item, step, opts, cut):
    yield {"type": "response.output_item.added", "output_index": index, "item": {"type": item["type"]}}
    delta = None
    if item["type"] == "reasoning":
        delta = ("reasoning_summary_text", "thinking")
    elif item["type"] == "message" and not opts.get("whole"):
        delta = ("refusal" if opts.get("refuse") else "output_text", step)
    if delta:
        yield {"type": f"response.{delta[0]}.delta", "output_index": index, "delta": delta[1]}
    if not cut:
        yield {"type": "response.output_item.done", "output_index": index, "item": item}


def closing_event(items, opts):
    """How the response ends, or None when the stream is cut off before it does."""
    if "fail" in opts:
        return {"type": "response.failed", "response": {
            "output": [], "error": {"code": opts["fail"], "message": "it failed"}}}
    response = {"output": items, "usage": {
        "input_tokens": opts.get("tokens", 100),
        "input_tokens_details": {"cached_tokens": opts.get("cached", 60), "cache_write_tokens": 10},
        "output_tokens": 5, "output_tokens_details": {"reasoning_tokens": 2}}}
    if "incomplete" in opts:
        return {"type": "response.incomplete", "response": {
            **response, "incomplete_details": {"reason": opts["incomplete"]}}}
    return None if opts.get("cut") else {"type": "response.completed", "response": response}


def reply(step, n):
    """Text, [tool, input] calls, or a dict: {"do": either, "tokens", "cut", "incomplete": reason, "fail": code,
    "refuse", "raw": arguments for the call, "whole": no deltas} or {"http": status, "body"}."""
    opts, step = (step, step.get("do", "")) if isinstance(step, dict) else ({}, step)
    if "http" in opts:
        return opts["http"], json.dumps(opts["body"]).encode()
    items = output_items(step, opts, n)
    events = [{"type": "response.created", "response": {}}]
    for i, item in enumerate(items):
        events += item_events(i, item, step, opts, opts.get("cut") and i == len(items) - 1)
    events += filter(None, [closing_event(items, opts)])
    stream = "".join(f"event: {e['type']}\ndata: {json.dumps({**e, 'sequence_number': i})}\n\n" for i, e in enumerate(events))
    return 200, (stream + "data: [DONE]\n\n").encode()


# ---- the mock service, and running ax against it ----

def unwrap_request(body):
    """For OpenAI's models the instructions are the first input item. Put them back where the checks look for them;
    test_instructions checks where they really are. A lite request (ChatGPT's GPT-5.6 on) offers its tools in an
    item before them: put those back in "tools" too."""
    def first():
        return (body.get("input") or [{}])[0]

    if first().get("type") == "additional_tools":
        spaces = body["input"].pop(0)["tools"]
        body["tools"] = [t for space in spaces for t in space.get("tools", [space])]
    if "instructions" not in body and first().get("role") == "developer":
        body["instructions"] = body["input"].pop(0)["content"][0]["text"]
    return body


class MockHandler(QuietHandler):
    def answer(self, status, out):
        self.send_response(status)
        self.send_header("content-length", str(len(out)))
        self.end_headers()
        self.wfile.write(out)

    def do_GET(self):
        self.dispatch(None)

    def do_POST(self):
        self.dispatch(self.rfile.read(int(self.headers["content-length"])))

    def dispatch(self, data):
        mock = self.server.mock
        with mock.lock:
            mock.paths.append(self.path)
            if self.path in mock.routes:
                form = None if data is None else dict(urllib.parse.parse_qsl(data.decode()))
                status, out = mock.routes[self.path](self.headers, form)
                self.answer(status, b"" if out is None else json.dumps(out).encode())
            elif not self.path.endswith("/responses") or data is None:  # data None: a WebSocket upgrade
                self.answer(404, b"{}")
            else:
                self.answer(*mock.respond(data, self.headers))


class Server:
    """Answers POST /v1/responses with script[i] (the last one repeats). See reply(). Requests for a summary
    get one and are kept apart. `routes` maps other paths to functions of (headers, form or None) -> (status, JSON)."""

    def __init__(self, script=("done",), routes=None):
        self.bodies, self.headers, self.paths, self.summaries, self.raw = [], [], [], [], []
        self.script, self.routes, self.lock = script, routes or {}, threading.Lock()
        self.http = http.server.ThreadingHTTPServer(("127.0.0.1", 0), MockHandler)
        self.http.mock = self
        threading.Thread(target=self.http.serve_forever, daemon=True).start()
        self.url = f"http://127.0.0.1:{self.http.server_port}"

    def respond(self, data, headers):
        self.raw.append(json.loads(data))
        body = unwrap_request(json.loads(data))
        self.headers.append(dict(headers))
        if body.get("tool_choice") == "none":
            self.summaries.append(body)
            return reply("THE SUMMARY", 1000 + len(self.summaries))
        self.bodies.append(body)
        step = self.script[min(len(self.bodies), len(self.script)) - 1]
        return reply(step(body, headers) if callable(step) else step, len(self.bodies))

    def sent_headers(self, i=0):
        return {k.lower(): v for k, v in self.headers[i].items()} if self.headers else {}

    def provider(self, prefix="OPENAI", key="KEY", path="/v1"):
        return {f"{prefix}_API_KEY": key, f"{prefix}_BASE_URL": self.url + path}

    def env(self, **more):
        return environment(**self.provider(), **more)

    def ax(self, *args, env=None, stdin="", prompt=True):
        """Runs ax against this server's OpenAI API, or with `env`. Returns its exit code and all it printed."""
        p = subprocess.run([AX, *args, *(["hi"] if prompt and not stdin else [])], cwd=ws, env=env or self.env(),
                           input=stdin, capture_output=True, text=True, timeout=60)
        return p.returncode, p.stdout + p.stderr


def environment(**more):
    """A clean environment with a HOME of its own."""
    return {"PATH": os.environ["PATH"], "HOME": tempfile.mkdtemp(dir=work), **more}


class Acp:
    """An editor talking to `serane acp`."""

    def __init__(self, env, *args):
        self.shown, self.ids = [], 0  # what the agent showed the user
        self.process = subprocess.Popen([AX, *args, "acp"], cwd=ws, env={"SHELL": "/bin/sh", **env},
                                        stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.process.stdin.close()
        self.process.wait(timeout=5)

    def call(self, method, params):
        self.ids += 1
        self.process.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.ids, "method": method, "params": params}) + "\n")
        for line in self.process.stdout:
            message = json.loads(line)
            if message.get("id") == self.ids:
                return message
            content = message.get("params", {}).get("update", {}).get("content")
            if isinstance(content, dict):
                self.shown.append(content.get("text", ""))

    def new_session(self):
        return self.call("session/new", {"cwd": ws, "mcpServers": []})

    def say(self, session, text="hi"):
        return self.call("session/prompt", {"sessionId": session, "prompt": [{"type": "text", "text": text}]})


def put(name, text):
    with open(f"{ws}/{name}", "w") as f:
        f.write(text)


def outputs(body):
    return [i for i in body["input"] if i["type"] == "function_call_output"]


def said(body):
    return [c["text"] for i in body["input"] if i["type"] == "message" and i["role"] == "user"
            for c in i["content"] if c["type"] == "input_text"]


def note_tag(body):
    secret = re.search("<serane-note ([0-9a-f]{32})>", body["instructions"]).group(1)
    return f"<serane-note {secret}>"


def usage_log(env):
    with open(f"{env['HOME']}/.serane/usage.jsonl") as f:
        return [json.loads(line) for line in f]


# ---- choosing a provider ----

def test_provider_by_key():
    for name, prefix, model in PROVIDERS:
        for args in ((), ("-s", name)):
            s = Server()
            code, out = s.ax(*args, env=environment(**s.provider(prefix, "KEY-" + name, "/v1/")))
            h = s.sent_headers()
            body = s.bodies[0] if s.bodies else {}
            vercel, opencode = name == "vercel", name == "opencode"
            # WebSocket requests are off by default, so OpenAI only POSTs too.
            sent = code == 0 and s.paths == ["/v1/responses"] and h["authorization"] == "Bearer KEY-" + name
            cache = ("prompt_cache_retention" not in body and "prompt_cache_options" not in body and
                     (body.get("caching") == "auto") == vercel and ("prompt_cache_key" in body) == (not opencode))
            own = (("x-session-affinity" in h) == vercel and ("x-opencode-session" in h) == opencode and
                   "x-api-key" not in h and not any(k.startswith("anthropic") for k in h))
            check(sent and cache and own and body["model"] == model and h["user-agent"].startswith("serane/"),
                  f"{name} {'with -s' if args else 'by its key alone'}", out + str(h))


def test_provider_conflicts():
    s = Server()
    urls = {f"{prefix}_BASE_URL": s.url + "/v1" for _, prefix, _ in PROVIDERS}
    both = environment(**urls, OPENAI_API_KEY="a", XAI_API_KEY="b")
    code, out = s.ax(env=both)
    check(code == 1 and not s.paths and "more than one provider is set up (openai, xai)" in out, "ax never guesses between two", out)
    for extra, args in (({"SERANE_PROVIDER": "grok"}, ()), ({"SERANE_PROVIDER": "openai"}, ("-s", "xai"))):
        s.bodies.clear()
        code, out = s.ax(*args, env={**both, **extra})
        check(code == 0 and s.bodies[0]["model"] == "grok-4.7", f"unless told: {extra} {args}", out)
    for args, status, message, what in (
            (("-s", "nope"), 1, "unknown provider nope", "an unknown provider is an error"),
            (("-p", "openai"), 2, "unknown option -p", "-p no longer selects a provider (use -s)"),
            (("-s", "vercel"), 1, "set AI_GATEWAY_API_KEY", "so is one without a key")):
        code, out = s.ax(*args, env=both)
        check(code == status and message in out, what, out)
    code, out = s.ax(env=environment())
    check(code == 1 and "serane login" in out and "XAI_API_KEY" in out, "with none, ax says how to set one up", out)
    code, out = s.ax("login", "page", "is", "broken", prompt=False)
    check(code == 2 and "serane -- login" in out, "a prompt that starts with login isn't a login", out)


# ---- what a request holds ----

def test_effort_per_model():
    for model, effort, want in (("gpt-x", "max", {"effort": "max"}), ("a/grok-9", "max", {"effort": "xhigh"}),
                                ("other", "low", {"effort": "low"}), ("gpt-x", "default", None)):
        s = Server()
        s.ax("-m", model, "-e", effort)
        check(s.bodies[0].get("reasoning") == want, f"effort {effort} for {model}", str(s.bodies[0].get("reasoning")))


def test_request_shape():
    s = Server()
    s.ax("--no-thinking")
    b = s.bodies[0]
    expected = {"reasoning": {"effort": "high"}, "include": ["reasoning.encrypted_content"]}
    check(all(b[k] == v for k, v in expected.items()) and b["store"] is False and b["stream"] is True and
          b["instructions"].startswith("You are serane") and not {"max_output_tokens", "messages", "system"} & set(b),
          "requests are stateless", str(b)[:300])

    freeform = {"apply_patch", "exec"}  # custom tools on OpenAI's GPT-5 and later

    def converted(tool):
        if tool["name"] in freeform and b["model"].startswith("gpt-"):
            return tool["type"] == "custom" and tool["format"] == {"type": "text"} and "raw text" in tool["description"]
        return tool["type"] == "function" and tool["strict"] is False and tool["parameters"]["type"] == "object"

    tools = b["tools"]
    check(all(converted(t) and "eager_input_streaming" not in t for t in tools) and
          {t["name"] for t in tools} == {"search", "read_file", "apply_patch", "bash", "exec", "tools"}, "tools are converted")


def read_terminal(s, *args):
    """Runs ax on a pseudo-terminal, as a person would, and returns what it drew."""
    pid, fd = pty.fork()
    if pid == 0:
        os.chdir(ws)
        os.execve(AX, [AX, *args], s.env(TERM="xterm"))
    out = b""
    while True:
        try:
            data = os.read(fd, 65536)
        except OSError:
            break
        if not data:
            break
        out += data
    os.waitpid(pid, 0)
    return out


def test_reasoning_summaries():
    """Asked for when a person watches (a terminal), and done without where OpenAI refuses them."""
    refusal = http_error(400, message="Your organization must be verified to generate reasoning summaries.",
                         param="reasoning.summary", code="unsupported_value")
    for script, asked in ((["hello"], ["auto"]), ([refusal, bash("pwd"), "hello"], ["auto", None, None])):
        s = Server(script)
        out = read_terminal(s, "--no-color", "hi")
        got = [b["reasoning"].get("summary") for b in s.bodies]
        check(got == asked and b"hello" in out and (b"thinking" in out.split(b"hello")[0]) and
              (b"reasoning summaries" in out) == (len(asked) > 1), f"reasoning summaries: {asked}", str(got) + out.decode())


def test_instructions():
    # OpenAI bills top-level instructions at the full rate on every request, so for its models they go
    # first in the input, where they are cached. Everyone else gets them as instructions.
    for model, in_input in (("gpt-x", True), ("openai/gpt-x", True), ("gpt-oss-120b", False), ("a/grok-9", False),
                            ("other", False)):
        s = Server()
        s.ax("-m", model)
        raw = s.raw[0]
        first = raw["input"][0]
        if in_input:
            placed = ("instructions" not in raw and first["role"] == "developer" and
                      first["content"][0]["text"].startswith("You are serane") and raw["input"][1]["role"] == "user")
        else:
            placed = raw.get("instructions", "").startswith("You are serane") and first["role"] == "user"
        check(placed, f"instructions for {model} go in the " + ("input" if in_input else "instructions"), json.dumps(raw)[:300])


# ---- usage and its log ----

def test_usage_report_and_log():
    cmd = bash("true")
    s = Server([{"do": do, "tokens": tokens, "cached": cached} for do, tokens, cached in
                ((cmd, 20000, 0), (cmd, 21000, 20000), (cmd, 22000, 900), ("done", 23000, 0))])
    env = s.env()
    code, out = s.ax("-y", env=env)
    check(code == 0 and out.count("prompt cache missed") == 1 and "900 of 22.0k input tokens came from the cache" in out,
          "a cache miss is reported, once a turn", out)
    check("4 requests" in out, "the turn says how many requests it made", out)
    lines = usage_log(env)
    check(len(lines) == 4 and lines[1]["cache_read"] == 20000 and lines[1]["input"] == 21000 - 20000 - 10 and
          all(x["ok"] and x["provider"] == "openai" and x["kind"] == "reply" and x["session"] for x in lines) and
          len({x["session"] for x in lines}) == 1, "every request's usage is logged", str(lines))


def last_logged(step, *args):
    s = Server([step])
    env = s.env()
    s.ax("-y", *args, env=env)
    return usage_log(env)[-1]


def test_usage_cost():
    # A model with a price in the catalog logs what its request costs at list prices: 1,000 tokens of which 400 were
    # cached and 10 written, so 590 uncached input, 400 read, 10 written (1.25x) and 5 output.
    priced = last_logged({"do": "done", "tokens": 1000, "cached": 400}, "-m", "gpt-5.6-luna")
    want = (590 * 0.2 + 400 * 0.02 + 10 * 0.2 * 1.25 + 5 * 1.2) / 1e6
    check(priced.get("cost_usd") is not None and abs(priced["cost_usd"] - want) < 1e-12,
          "a priced model logs its cost at list prices", str(priced))
    unpriced = last_logged("done", "-m", "gpt-x")
    check("cost_usd" not in unpriced, "a model without a price logs no cost", str(unpriced))


def test_usage_log_off():
    s = Server()
    env = s.env(SERANE_USAGE_LOG="off")
    s.ax(env=env)
    check(not os.path.exists(f"{env['HOME']}/.serane/usage.jsonl"), "SERANE_USAGE_LOG=off turns the log off")


# ---- the tool loop ----

def test_loop():
    put("a.txt", "file contents\n")
    calls = read() + read("missing.txt")
    s = Server([calls, bash("pwd"), "all done"])
    code, out = s.ax()
    first, second, third = s.bodies
    kinds = [i["type"] for i in second["input"]]
    check(code == 0 and "all done" in out and
          kinds == ["message", "reasoning"] + ["function_call"] * 2 + ["function_call_output"] * 2, "the loop works", out + str(kinds))
    reasoning = {"type": "reasoning", "id": "rs_1", "summary": [{"type": "summary_text", "text": "thinking"}],
                 "encrypted_content": "ENC1"}
    made = [{"type": "function_call", "id": f"fc_1_{i}", "call_id": f"call_1_{i}", "name": name,
             "arguments": json.dumps(arg), "status": "completed"} for i, (name, arg) in enumerate(calls)]
    check(second["input"][1:4] == [reasoning, *made], "output items are sent back unchanged", str(second["input"]))
    good, bad = outputs(second)
    check(good["call_id"] == "call_1_0" and "file contents" in good["output"] and bad["output"].startswith("[failed]\n"),
          "results are matched to calls, and failures marked", str([good, bad]))
    check(third["input"][:len(second["input"])] == second["input"] and
          all(third[k] == first[k] for k in ("instructions", "tools", "prompt_cache_key")), "earlier input never changes")
    check("in 90 (cache read 180, write 30, 60% cached) · out 15" in out and "thinking" not in out,
          "usage is accurate and unsolicited summaries stay hidden", out)


def test_reply_without_deltas():
    code, out = Server([{"do": "all at once", "whole": True}]).ax()
    check(code == 0 and out.count("all at once") == 1, "a reply without deltas is shown", out)


def test_notes_are_tagged():
    # A command's output can't write ax's tags here either.
    s = Server([write("t.json", "{"), "done"])
    s.ax("-y")
    note = f"{note_tag(s.bodies[0])}\nt.json: [serane check] invalid JSON"
    check(note in outputs(s.bodies[1])[0]["output"], "notes are tagged")


# An MCP server with one tool that returns an image.
IMAGE_SERVER = f"""
import json, sys
results = {{
    "initialize": {{"protocolVersion": "2025-11-25", "capabilities": {{"tools": {{}}}}}},
    "tools/list": {{"tools": [{{"name": "shot", "inputSchema": {{"type": "object"}}}}]}},
    "tools/call": {{"content": [{{"type": "text", "text": "here"}}, {{"type": "image", "mimeType": "image/png", "data": "{PNG}"}}]}},
}}
for line in sys.stdin:
    m = json.loads(line)
    if "id" not in m:
        continue
    answer = {{"result": results[m["method"]]}} if m["method"] in results else {{"error": {{"code": -32601, "message": "no"}}}}
    print(json.dumps({{"jsonrpc": "2.0", "id": m["id"], **answer}}), flush=True)
"""


def test_images():
    s = Server([[["mcp__m__shot", {}], *read()], "done"])
    env = s.env()
    os.makedirs(env["HOME"] + "/.serane")
    with open(env["HOME"] + "/.serane/mcp.json", "w") as f:
        json.dump({"mcpServers": {"m": {"command": sys.executable, "args": ["-c", IMAGE_SERVER]}}}, f)
    code, out = s.ax("-y", env=env)
    tail = s.bodies[1]["input"][-3:]
    image = {"type": "input_image", "image_url": "data:image/png;base64," + PNG}
    check(code == 0 and [i["type"] for i in tail] == ["function_call_output"] * 2 + ["message"] and
          tail[0]["output"].startswith("here\n[image") and tail[2]["content"][1] == image,
          "images follow all the results", str(tail)[:600])


# ---- failures ----

def test_retries():
    s = Server([{"do": bash("touch cut.txt"), "cut": True}, "whole"])
    code, out = s.ax("-y")
    check(code == 0 and len(s.bodies) == 2 and s.bodies[0] == s.bodies[1] and "ignore it" in out and
          not os.path.exists(f"{ws}/cut.txt"), "a reply that is cut off is requested again", out)
    s = Server([{"do": "", "fail": "server_error"}, "fine"])
    code, out = s.ax()
    check(code == 0 and len(s.bodies) == 2, "so is one that fails partway", out)


def test_final_errors():
    # each with what ax must pass on
    for step, want in (
            (http_error(429, code="insufficient_quota", message="pay up"), "pay up"),
            ({"do": "", "fail": "subscription_sharing_usage_limit_exceeded"}, "subscription_sharing_usage_limit_exceeded"),
            ({"do": "", "fail": "bio_policy"}, "bio_policy"),
            ({"http": 403, "body": {"detail": "not here"}}, "not here"),
            ({"http": 401, "body": {"code": "bad", "error": "wrong key"}}, "bad")):
        s = Server([step, "no"])
        code, out = s.ax()
        check(code == 1 and len(s.bodies) == 1 and want in out, f"but not {want}", out)


def test_incomplete_replies():
    for reason in ("max_output_tokens", "something"):
        code, out = Server([{"incomplete": reason, "do": "half"}]).ax()
        check(code == 1, f"stopping at {reason} exits 1", out)
    s = Server([{"incomplete": "max_output_tokens", "do": [["bash", {}]], "raw": '{"command": "touch cut.t'}, "done"])
    s.ax("-y")
    call = [i for i in s.bodies[1]["input"] if i["type"] == "function_call"][0]
    check("Not run" in outputs(s.bodies[1])[0]["output"] and call["arguments"] == "{}", "a truncated call doesn't run", str(call))
    s = Server([{"incomplete": "something", "do": bash("touch odd.txt")}, "done"])
    s.ax("-y")
    check("Not run" in outputs(s.bodies[1])[0]["output"] and not os.path.exists(f"{ws}/odd.txt"),
          "nor does one in a reply that is incomplete for another reason", str(outputs(s.bodies[1])))


def test_refusals():
    s = Server([{"do": "I can't help", "refuse": True}, "ok"])
    code, out = s.ax(stdin="BAD\nnext\n")
    check("I can't help" in out and "declined" in out and "BAD" not in str(s.bodies[1]["input"]), "refusals are removed", out)


def test_rejected_result():
    def reject_contents(body, headers):
        if "file contents" in str(body["input"]):
            return http_error(400, message="bad input", param="input[3]")
        return "recovered"

    s = Server([read(), reject_contents, reject_contents, reject_contents])
    code, out = s.ax()
    check(code == 0 and "recovered" in out and "didn't accept its result" in outputs(s.bodies[-1])[0]["output"],
          "a rejected result is replaced", out)


# ---- compaction ----

def test_compaction_request():
    s = Server([read(), {"tokens": 160000, "do": read()}, {"tokens": 100, "do": write("a.txt", "x")}, "done"])
    code, out = s.ax("-y")
    asked, before, kept = s.summaries[0], s.bodies[1], s.bodies[2]["input"]
    check(code == 0 and len(s.summaries) == 1 and asked["input"][:-1] == before["input"] and
          all(asked[k] == s.bodies[0][k] for k in ("instructions", "tools")),
          "the summary covers exactly an earlier request", out)
    summary = kept[0]["content"][0]["text"]
    check([i["type"] for i in kept] == ["message", "reasoning", "function_call", "function_call_output"] and
          summary.startswith(note_tag(s.bodies[0])) and "THE SUMMARY" in summary and kept[1]["encrypted_content"] == "ENC2",
          "and the latest reply is kept", str(kept))
    check("THE SUMMARY" not in out and "context compacted" in out, "the summary isn't shown as a reply", out)
    check("Not written" in outputs(s.bodies[3])[-1]["output"], "files must be read again before replacing them")


def test_too_long():
    for too_long in ({"do": "", "fail": "context_length_exceeded"},
                     http_error(400, code="context_length_exceeded", message="too big")):
        s = Server([read(), read(), lambda b, h: "done" if "THE SUMMARY" in str(b["input"]) else too_long])
        code, out = s.ax()
        check(code == 0 and len(s.summaries) == 1 and "just summarized" in outputs(s.bodies[-1])[-1]["output"],
              f"a conversation that gets too long is compacted ({'HTTP' if 'http' in too_long else 'stream'} error)", out)


def test_compact_command():
    s = Server(["one", "two", "three"])
    code, out = s.ax(stdin="a\n/compact\nb\n/compact\nc\n")
    check(len(s.summaries) == 2 and "THE SUMMARY" in str(s.summaries[1]["input"]) and
          str(s.bodies[2]["input"]).count("THE SUMMARY") == 1 and said(s.bodies[2])[-1] == "c", "/compact works, twice", out)


def test_window_setting():
    # A smaller context window than 150K moves automatic compaction to 85% of it.
    for window, want in (("100000", 1), (None, 0)):
        s = Server([read(), {"tokens": 90000, "do": read()}, "done"])
        code, out = s.ax(env=s.env(**({"SERANE_CONTEXT_WINDOW": window} if window else {})))
        check(code == 0 and len(s.summaries) == want, f"90K tokens with a window of {window or 'unknown'}: {want} summaries", out)
    s = Server()
    code, out = s.ax(env=s.env(SERANE_CONTEXT_WINDOW="big"))
    check(code == 2 and "SERANE_CONTEXT_WINDOW" in out and not s.bodies, "a window that isn't a number is an error", out)


def test_window_learned():
    # One that a "too long" error states is used from then on, so it isn't hit again.
    too_long = http_error(400, code="context_length_exceeded",
                          message="This model's maximum context length is 100000 tokens.")
    pending = [too_long]

    def step(body, headers):
        if pending and len(s.bodies) == 3:
            return pending.pop()
        return {"tokens": 90000, "do": read()} if len(s.bodies) < 6 else "done"

    s = Server([read(), read(), step])
    code, out = s.ax()
    check(code == 0 and len(s.summaries) >= 2, "a window stated in an error is learned", out)


# ---- prompt cache lifetime and effort ----

def cached_request(retention, *args, prefix="OPENAI"):
    """The request and headers sent with SERANE_CACHE_RETENTION."""
    s = Server()
    env = environment(**s.provider(prefix))
    if retention:
        env["SERANE_CACHE_RETENTION"] = retention
    code, out = s.ax(*args, env=env)
    check(code == 0, f"runs with {retention} {args}", out)
    return s.bodies[0], s.sent_headers()


def test_retention():
    # SERANE_CACHE_RETENTION picks the lifetime, and the catalog says how each model asks for it.
    b, _ = cached_request("long")
    check(b.get("prompt_cache_options") == {"ttl": "12h"} and "prompt_cache_retention" not in b,
          "GPT-5.6 and later: a 12-hour lifetime through prompt_cache_options", str(b.get("prompt_cache_options")))
    b, _ = cached_request("long", "-m", "gpt-5.2")
    check(b.get("prompt_cache_retention") == "24h" and "prompt_cache_options" not in b, "earlier models: 24 hours", str(b)[:200])
    b, _ = cached_request("none")
    check(b.get("prompt_cache_options") == {"mode": "explicit"} and "prompt_cache_key" not in b, "none caches nothing", str(b)[:200])
    b, _ = cached_request("long", prefix="XAI")
    check("prompt_cache_retention" not in b and "prompt_cache_options" not in b and "prompt_cache_key" in b,
          "xAI has no lifetime to ask for", str(b)[:200])
    b, h = cached_request("long", "-m", "anthropic/claude-opus-5.5", prefix="AI_GATEWAY")
    check(b.get("caching") == "auto" and b.get("cache_ttl") == "1h" and h.get("x-session-affinity") == b["prompt_cache_key"],
          "Claude through Vercel: the gateway adds Anthropic's markers, for an hour", str(b)[:200])


def test_retention_refused():
    s = Server()
    code, out = s.ax(env=s.env(SERANE_CACHE_RETENTION="forever"))
    check(code == 2 and "SERANE_CACHE_RETENTION" in out, "an unknown retention is an error", out)

    # Not every model takes the long lifetime. Then it's left out, and the request goes on.
    refused = http_error(400, message="Unsupported parameter: 'prompt_cache_options.ttl'", param="prompt_cache_options")
    s = Server([lambda b, h: refused if "prompt_cache_options" in b else "fine"])
    code, out = s.ax(stdin="a\nb\n", env=s.env(SERANE_CACHE_RETENTION="long"))
    check(code == 0 and "fine" in out and len(s.bodies) == 3 and "prompt_cache_options" not in s.bodies[2] and
          out.count("long prompt cache lifetime") == 1, "a refused lifetime is dropped once", out)

    # A second rejection can still name the field the gateway already asked us to drop.
    s = Server([refused, refused, "unneeded retry"])
    code, out = s.ax(env=s.env(SERANE_CACHE_RETENTION="long"))
    check(code != 0 and len(s.bodies) == 2 and "prompt_cache_options" not in s.bodies[1] and
          out.count("long prompt cache lifetime") == 1 and "HTTP 400" in out,
          "a rejection after dropping the lifetime is reported without resending the same request", out)


def updates(items):
    return [i for i in items if i["type"] == "configuration_update"]


def two_efforts(*model):
    """A conversation at high effort, then continued at low."""
    s = Server(["one", "two", "three"])
    env = s.env()
    s.ax(*model, "-e", "high", env=env)
    code, out = s.ax("-c", *model, "-e", "low", env=env)
    return s, env, code, out


def test_effort_updates():
    # Where the model takes effort changes in the conversation, they go there, and the request keeps its effort.
    s, env, code, out = two_efforts()
    first, second = s.bodies
    n = len(first["input"])
    change = {"type": "configuration_update", "reasoning": {"effort": "low"}}
    check(code == 0 and second["reasoning"]["effort"] == "high" and json.dumps(second["input"][:n]) == json.dumps(first["input"]) and
          updates(second["input"]) == [change] and second["input"][-2]["type"] == "configuration_update" and
          second["input"][-1]["role"] == "user" and "can't reuse the prompt cache" not in out,
          "a lower effort is a configuration_update before the prompt", out + json.dumps(second["input"][n:])[:400])
    code, out = s.ax("-c", "-e", "low", env=env)
    third = s.bodies[2]
    check(code == 0 and third["reasoning"]["effort"] == "high" and
          json.dumps(third["input"][:len(second["input"])]) == json.dumps(second["input"]) and
          len(updates(third["input"])) == 1, "and stays where it is, without another one", out)


def test_effort_on_request():
    s, _, code, out = two_efforts("-m", "gpt-5.2")
    check(code == 0 and s.bodies[1]["reasoning"]["effort"] == "low" and not updates(s.bodies[1]["input"]),
          "other models get the new effort on the request", out)


# ---- saved sessions ----

def saved_conversation():
    """A conversation with tool calls, resumed once: the server, its environment and the first run's last request."""
    put("a.txt", "file contents\n")
    calls = read() + bash("pwd")
    s = Server([calls, "FIRST", calls, "SECOND", "THIRD", "FOURTH"])
    env = s.env()
    s.ax("-m", "gpt-x", env=env)
    code, out = s.ax("-c", env={**env, "ANTHROPIC_API_KEY": "other"})
    old, new = s.bodies[1], s.bodies[2]
    n = len(old["input"])
    check(code == 0 and json.dumps(new["input"][:n]) == json.dumps(old["input"]) and "ENC2" in json.dumps(new["input"][n:]) and
          all(json.dumps(old[k]) == json.dumps(new[k]) for k in ("instructions", "tools", "model", "prompt_cache_key", "reasoning")),
          "resuming sends the same request, with its encrypted reasoning", out + str(new)[:500])
    check("has been resumed" in str(said(new)), "and a note", str(said(new)))
    return s, env, old


def test_resume():
    s, env, old = saved_conversation()
    code, out = s.ax("-c", "-m", "gpt-y", env=env)
    check(code == 0 and "ENC" not in json.dumps(s.bodies[4]) and s.bodies[4]["model"] == "gpt-y",
          "another model doesn't get it", out)
    s.ax("-c", stdin="/compact\n", env=env)
    code, out = s.ax("-c", env=env)
    last = said(s.bodies[-1])
    check(code == 0 and len(s.summaries) == 1 and "THE SUMMARY" in last[0] and "file contents" not in str(s.bodies[-1]),
          "a summary is restored", out + str(last))
    code, out = s.ax("-c", "-s", "xai", env={**env, **s.provider("XAI", "x")})
    check(code == 1 and "can't be continued with xai" in out, "a session stays with its provider", out)

    listing = s.ax("sessions", env=env, prompt=False)[1]
    sid = re.search("([0-9]{8}-[0-9]{6}-[0-9a-f]{8})", listing).group(1)
    code, out = s.ax("--session", sid, "--fork", "--at", "1", env=env)
    fork, n = s.bodies[-1], len(old["input"])
    check(code == 0 and json.dumps(fork["input"][:n]) == json.dumps(old["input"]) and "ENC2" in json.dumps(fork["input"][n:]) and
          "THE SUMMARY" not in str(fork) and all(json.dumps(old[k]) == json.dumps(fork[k]) for k in ("instructions", "tools", "model")),
          "a fork from before a summary has the original items", out + str(fork)[:500])
    x = Server()
    code, out = x.ax("-s", "xai", "--attach", sid, env={**env, **x.provider("XAI", "x")})
    check(code == 0 and "it was with openai, and will be sent to xai" in out and "FIRST" in str(said(x.bodies[0])) and
          "ENC" not in str(x.bodies[0]), "a chat can be attached for another provider, and ax says so", out)


# ---- listing models ----

def test_models():
    def model(name, **more):
        return {"id": name, **more}

    listed = [model("good", type="language", tags=["tool-use"]), model("no-tools", type="language", tags=[]),
              model("picture", type="image"), model("plain"), model("odd\x1b[8m"), model("openai-style", type="model"),
              model("other", type="chat", recommended_api="messages", api={"messages": {}})]
    s = Server(routes={"/v1/models": lambda headers, form: (200, {"object": "list", "data": listed})})
    code, out = s.ax("models", "-s", "vercel", prompt=False, env=environment(AI_GATEWAY_BASE_URL=s.url + "/v1"))
    check(code == 0 and out.splitlines() == ["good", "plain", "odd\\x1b[8m", "openai-style", "other  (translated from messages)"],
          "ax models lists models that can be used", out)
    code, out = s.ax("models", "-s", "openai", prompt=False, env=environment())
    check(code == 1 and "set OPENAI_API_KEY" in out, "and needs a key where the provider does", out)


# ---- ACP ----

def test_acp():
    """A model change mid-session, and a provider that isn't set up."""
    s = Server([{"do": read(), "tokens": 20000, "cached": 0},
                {"do": "one", "tokens": 21000, "cached": 20000}, {"do": "two", "tokens": 22000, "cached": 0}])
    with Acp(s.env()) as editor:
        new = editor.new_session()["result"]
        sid = new["sessionId"]
        first = editor.say(sid)["result"]
        editor.call("session/set_config_option", {"sessionId": sid, "configId": "model", "value": "gpt-6.2-astra"})
        editor.say(sid)
    usage = {"inputTokens": 41000, "outputTokens": 10, "cachedReadTokens": 20000, "cachedWriteTokens": 20,
             "totalTokens": 41010}
    check(first.get("usage") == usage, "a prompt's response has its usage", str(first))
    text = "".join(editor.shown)
    check("the model changed, so the next request can't reuse the prompt cache" in text and "prompt cache missed" not in text,
          "changing the model warns about the cache, instead of reporting a miss", text)
    options = [o["value"] for o in new["configOptions"][0]["options"]]
    check(options == ["gpt-6.2-sol", "gpt-6.2-astra"], "ACP offers the provider's models", str(options))
    last = s.bodies[-1]
    items = last["input"]
    check(last["model"] == "gpt-6.2-astra" and not any(i["type"] == "reasoning" or "id" in i for i in items) and
          [i["call_id"] for i in items if "call_id" in i] == ["call_1_0"] * 2 and
          any(i.get("phase") == "final_answer" for i in items),
          "another model's reasoning is left out, and the rest is kept", str(items))
    with Acp(environment(), "-s", "xai") as editor:
        error = editor.new_session()["error"]
    check(error["code"] == -32000 and "XAI_API_KEY" in error["message"], "ACP says what is missing", str(error))


def test_acp_keeps_the_editors_provider():
    # A key from the editor must not go to an address, or lose out to a provider, from the shell's startup files.
    for shell, label in (("/bin/sh", "the editor's provider wins"), ("/bin/bash", "also over bash's startup files")):
        other, theirs = Server(), Server()
        env = environment(**theirs.provider("XAI", "EDITOR"))
        for name in (".profile", ".bash_profile"):
            with open(f"{env['HOME']}/{name}", "w") as f:
                f.write(f"export OPENAI_API_KEY=x OPENAI_BASE_URL={other.url}/v1 ANTHROPIC_API_KEY=y "
                        f"ANTHROPIC_BASE_URL={other.url} SERANE_PROVIDER=openai\n")
        with Acp({**env, "SHELL": shell}) as editor:
            editor.say(editor.new_session()["result"]["sessionId"])
        check(not other.paths and theirs.headers[0]["authorization"] == "Bearer EDITOR", label, str(other.paths))


# ---- Sign in with ChatGPT ----

class ChatGpt:
    """OpenAI's side of "Sign in with ChatGPT", and the user's browser."""

    def __init__(self, script=("done",)):
        self.claims, self.lifetime = {}, 3600
        self.scope = "openid profile email offline_access resource.invoke chatgpt.tokens.use.direct"
        self.authorized, self.tokens, self.revoked, self.n, self.refresh_error = None, [], [], 0, None
        self.valid = None
        self.tamper = lambda token: token  # applied to each ID token
        keys = [{"kty": "RSA", "kid": "other", "n": b64(b"\xff" * 256), "e": "AQAB"}, JWK]
        models = [{"slug": "shown", "visibility": "list"}, {"slug": "hidden", "visibility": "hide"}]
        self.server = Server(script, {
            "/api/accounts/oauth/token": self.token, "/api/accounts/oauth/revoke": self.revoke,
            "/.well-known/jwks.json": lambda h, f: (200, {"keys": keys}),
            "/v1/models": lambda h, f: (200, {"models": models})})
        self.env = environment(SERANE_TEST_CHATGPT=self.server.url)
        self.file = self.env["HOME"] + "/.serane/chatgpt.json"

    def ax(self, *args, env=None, **kw):
        return self.server.ax(*args, env=env or self.env, **kw)

    def saved(self):
        with open(self.file) as f:
            return json.load(f)

    def edit(self, **session):
        data = self.saved()
        data["session"].update(session)
        with open(self.file, "w") as f:
            json.dump(data, f)

    def refused_grant(self, form):
        """The error for a token request that must fail, or None."""
        if form["grant_type"] == "refresh_token":
            if self.refresh_error:
                return self.refresh_error
            if form["refresh_token"] != f"refresh{self.n}":
                return 400, {"error": "refresh_token_reused"}
            return None
        challenge = b64(hashlib.sha256(form["code_verifier"].encode()).digest())
        if form["redirect_uri"] != self.authorized["redirect_uri"] or challenge != self.authorized["code_challenge"]:
            return 400, {"error": "invalid_grant"}
        return None

    def token(self, headers, form):
        self.tokens.append(form)
        refused = self.refused_grant(form)
        if refused:
            return refused
        self.n += 1
        self.valid = f"access{self.n}"
        out = {"access_token": self.valid, "refresh_token": f"refresh{self.n}", "token_type": "Bearer",
               "expires_in": self.lifetime, "scope": self.scope}
        if form["grant_type"] != "refresh_token":
            claims = {"iss": self.server.url, "aud": form["client_id"], "sub": "user-1", "email": "me@example.com",
                      "nonce": self.authorized["nonce"], "exp": int(time.time()) + 600, **self.claims}
            out["id_token"] = self.tamper(sign(claims))
        return 200, out

    def revoke(self, headers, form):
        self.revoked.append(form)
        return 200, None

    def browser(self, a, back):
        """The redirect back to ax, after the user allows it."""
        query = {"code": "C0DE", "state": a["state"], "scope": self.scope}
        if a["client_id"] == "dynamic_agent_client":
            query["client_id"] = "oaiapp_1"
        query = back(query) if back else query
        self.page = urllib.request.urlopen(a["redirect_uri"] + "?" + urllib.parse.urlencode(query), timeout=5).read().decode()

    def login(self, back=None, before=None, interrupt=False, args=("login",)):
        p = subprocess.Popen([AX, *args], cwd=ws, env=self.env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True)
        p.stdout.readline()
        self.authorize_url = p.stdout.readline().strip()
        self.authorized = a = dict(urllib.parse.parse_qsl(urllib.parse.urlsplit(self.authorize_url).query))
        if interrupt:
            p.send_signal(signal.SIGINT)
        else:
            if before:
                before(a)
            self.browser(a, back)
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
    """Signing in from an editor, as the gx app does: in its terminal, while `serane acp` goes on running."""
    c = ChatGpt()
    terminal = {"protocolVersion": 1, "clientCapabilities": {"auth": {"terminal": True}}}

    def offered(params, *args, **env):
        with Acp({**c.env, **env}, *args) as editor:
            return editor.call("initialize", params)["result"]["authMethods"]

    check(offered({"protocolVersion": 1}) == [] and offered(terminal, "-s", "xai") == [] and offered(terminal, SERANE_PROVIDER="openai") == [],
          "ACP only offers signing in if it can work")
    check(len(offered(terminal, "-s", "codex")) == 1, "also if ChatGPT is chosen")
    with Acp(c.env) as editor:
        [method] = editor.call("initialize", terminal)["result"]["authMethods"]
        error = editor.new_session()["error"]
        check(method["type"] == "terminal" and method["args"] == ["login"] and error["code"] == -32000, "ACP offers to sign in", str(error))
        code, out = c.login(args=("acp", *method["args"]))
        check(code == 0 and "Signed in to ChatGPT" in out, "what it says to run signs in", out)
        answer = editor.say(editor.new_session()["result"]["sessionId"])
        check(answer["result"]["stopReason"] == "end_turn" and c.server.headers[-1]["authorization"] == "Bearer access1",
              "and then the same process works, without a restart", str(answer))


def stray_requests(authorized):
    """Other things that connect to the port."""
    for path in ("/favicon.ico", "/auth/callback?code=x&state=wrong", "/callback?state=" + authorized["state"]):
        try:
            urllib.request.urlopen(urllib.parse.urljoin(authorized["redirect_uri"], path), timeout=5)
            raise SystemExit("FAIL: a stray request was accepted: " + path)
        except urllib.error.HTTPError as e:
            check(e.code == 404, f"ignored: {path.split('&')[0][:30]}")


def check_authorization_request(c, a):
    check(c.authorize_url.startswith(c.server.url + "/api/accounts/authorize?"), "the request goes to the issuer", c.authorize_url)
    fixed = {"client_id": "dynamic_agent_client", "agent_name_hint": "serane", "response_type": "code",
             "code_challenge_method": "S256", "resource": "https://api.openai.com/v1"}
    uuid4 = "urn:uuid:[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}"
    check(all(a[k] == v for k, v in fixed.items()) and re.fullmatch(uuid4, a["ext_agent_host_id"]) and
          re.fullmatch(r"http://127\.0\.0\.1:\d+/auth/callback", a["redirect_uri"]) and
          "chatgpt.tokens.use.direct" in a["scope"].split() and "prompt" not in a, "the request follows the docs", str(a))


def check_plan_use(c):
    code, out = c.ax()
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
    code, out = c.ax(env={**c.env, "SERANE_CACHE_RETENTION": "none"})
    check(code == 0 and "prompt_cache_key" not in c.server.bodies[-1] and
          not {"session-id", "x-client-request-id"} & set(c.server.headers[-1]),
          "the ChatGPT plan omits the cache key and session headers when caching is off", out)
    code, out = c.ax("models", "-s", "codex", prompt=False)
    check(code == 0 and out == "shown\n", "ax models lists the plan's models", out)


def check_sign_out(c, first, host_id):
    c.login()
    again = c.authorized
    check(again["client_id"] == "oaiapp_1" and again["ext_agent_host_id"] == first["ext_agent_host_id"] and
          "agent_name_hint" not in again and all(again[k] != first[k] for k in ("state", "nonce", "code_challenge")),
          "signing in again doesn't register ax again", str(again))
    code, out = c.ax("logout", prompt=False)
    saved = c.saved()
    revoked = {"token": "refresh2", "token_type_hint": "refresh_token", "client_id": "oaiapp_1"}
    check(code == 0 and c.revoked[-1] == revoked and not saved["session"] and "refresh2" not in json.dumps(saved) and
          saved["client_id"] == "oaiapp_1" and saved["host_id"] == host_id, "signing out revokes the session", out + str(saved))
    code, out = c.ax("-s", "chatgpt")
    check(code == 1 and "run `serane login`" in out, "and ax says to sign in", out)


def test_login():
    c = ChatGpt([read("cache-fixture.txt"), "done"])
    put("cache-fixture.txt", "Mock tool result\n")
    code, out = c.login(before=stray_requests)
    a, saved = c.authorized, c.saved()
    check(code == 0 and "Signed in to ChatGPT as me@example.com" in out and "go back to serane" in c.page, "signing in", out)
    check_authorization_request(c, a)
    check(c.tokens[0]["client_id"] == "oaiapp_1" and "client_secret" not in c.tokens[0], "the issued client ID is used")
    check(stat.S_IMODE(os.stat(c.file).st_mode) == 0o600 and stat.S_IMODE(os.stat(os.path.dirname(c.file)).st_mode) == 0o700,
          "only the user can read the session")
    check("access1" not in out and "refresh1" not in out, "tokens aren't printed", out)
    check_plan_use(c)
    check_sign_out(c, a, saved["host_id"])


def refused(what, want, c, **kw):
    """A sign-in that must fail and leave no session."""
    code, out = c.login(**kw)
    session = c.saved().get("session") if os.path.exists(c.file) else None
    check(code == 1 and want in out and not session, what, out + str(session))


def test_refused_in_browser():
    c = ChatGpt()
    refused("declining in the browser", "declined", c, back=lambda q: {"error": "access_denied", "state": q["state"]})
    check(not c.tokens, "no code is exchanged then")
    refused("a registration without a client ID", "wasn't completed", ChatGpt(), back=lambda q: {"code": "C", "state": q["state"]})


def test_wrong_claims():
    for claims in ({"iss": "https://evil.example"}, {"aud": "someone-else"}, {"nonce": "old"}, {"exp": 1}, {"sub": ""}):
        c = ChatGpt()
        c.claims = claims
        refused(f"an ID token with the wrong {list(claims)[0]}", "isn't for this sign-in", c)
        check(c.revoked, "its session is revoked")


def test_bad_signatures():
    def changed(token):
        header, body, signature = token.split(".")
        claims = {**json.loads(base64.urlsafe_b64decode(body + "==")), "email": "x@example.com"}
        return f"{header}.{b64(json.dumps(claims).encode())}.{signature}"

    def relabelled(header):
        return lambda token: b64(header) + "." + token.split(".", 1)[1]

    for what, tamper in (
            ("a changed ID token", changed),
            ("no signature", lambda t: ".".join(t.split(".")[:2]) + "."),
            ("alg none", lambda t: b64(b'{"alg":"none","kid":"k1"}') + "." + t.split(".")[1] + "."),
            ("an unknown key", relabelled(b'{"alg":"RS256","kid":"other"}'))):
        c = ChatGpt()
        c.tamper = tamper
        refused(what, "signature isn't valid", c)


def test_plan_not_allowed():
    c = ChatGpt()
    c.scope = "openid profile email offline_access resource.invoke"
    refused("signing in without allowing plan use", "didn't let serane use your ChatGPT plan", c)
    check(c.revoked and c.saved()["client_id"] == "oaiapp_1", "its tokens are revoked, and the registration kept")
    c.scope += " chatgpt.tokens.use.direct"
    code, out = c.login()
    check(code == 0 and c.authorized["prompt"] == "consent", "the next sign-in asks for it again", out)
    code, out = c.login(back=lambda q: {**q, "client_id": "oaiapp_2"})
    check(code == 1 and "different registration" in out and c.saved()["session"]["access_token"] == "access2",
          "a reply for another registration is refused, and the old session kept", out)


def test_login_interrupted():
    code, out = ChatGpt().login(interrupt=True)
    check(code == 130, "Ctrl-C cancels signing in", out)


def signed_in():
    c = ChatGpt()
    c.login()
    return c


def test_concurrent_refresh():
    c = signed_in()
    c.edit(expires_at=time.time() + 60)
    runs = [subprocess.Popen([AX, "hi"], cwd=ws, env=c.env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True) for _ in range(4)]
    outs = [p.communicate(timeout=30)[0] for p in runs]
    check(all(p.returncode == 0 for p in runs) and len(c.tokens) == 2 and
          all(h["authorization"] == "Bearer access2" for h in c.server.headers), "four at once refresh only once", str(outs))
    request = {"grant_type": "refresh_token", "client_id": "oaiapp_1", "refresh_token": "refresh1",
               "resource": "https://api.openai.com/v1"}
    check(c.tokens[1] == request and c.saved()["session"]["refresh_token"] == "refresh2" and
          stat.S_IMODE(os.stat(c.file).st_mode) == 0o600, "and the new refresh token is saved", str(c.tokens))


def test_rejected_token():
    c = signed_in()
    c.server.script = [lambda b, h: "ok" if h["authorization"] == "Bearer " + c.valid else
                       http_error(401, code="subscription_sharing_invalid_user", message="no")]
    c.valid = "gone"
    code, out = c.ax()
    check(code == 0 and len(c.tokens) == 2, "a rejected token is replaced", out)
    before = len(c.server.bodies)
    c.server.script = [http_error(401, message="still no")]
    code, out = c.ax()
    check(code == 1 and len(c.server.bodies) == before + 2 and "still no" in out, "but only once", out)


def test_refresh_fails():
    c = signed_in()
    c.server.script = ["ok"]
    c.refresh_error = (503, {})
    c.edit(expires_at=time.time() + 60)
    code, out = c.ax()
    check(code == 0, "a token that still works is used if it can't be refreshed", out)
    c.edit(expires_at=time.time() - 60)
    code, out = c.ax()
    check(code == 1 and "couldn't refresh" in out and c.saved()["session"], "one that has expired isn't, but the session is kept", out)
    c.refresh_error = (400, {"error": "invalid_grant"})
    code, out = c.ax()
    check(code == 1 and "sign in again" in out and not c.saved()["session"] and c.saved()["client_id"] == "oaiapp_1",
          "a session that has ended is removed", out)


TESTS = [test_provider_by_key, test_provider_conflicts, test_effort_per_model, test_request_shape, test_reasoning_summaries,
         test_instructions, test_usage_report_and_log, test_usage_cost, test_usage_log_off, test_loop,
         test_reply_without_deltas, test_notes_are_tagged, test_images, test_retries, test_final_errors,
         test_incomplete_replies, test_refusals, test_rejected_result, test_compaction_request, test_too_long,
         test_compact_command, test_window_setting, test_window_learned, test_retention, test_retention_refused,
         test_effort_updates, test_effort_on_request, test_resume, test_models, test_acp, test_acp_keeps_the_editors_provider]
SIGN_IN_TESTS = [test_acp_login, test_login, test_refused_in_browser, test_wrong_claims, test_bad_signatures,
                 test_plan_not_allowed, test_login_interrupted, test_concurrent_refresh, test_rejected_token, test_refresh_fails]

with tempfile.TemporaryDirectory() as work:
    work = os.path.realpath(work)
    ws = os.path.join(work, "ws")
    os.makedirs(ws)
    if shutil.which("openssl"):
        make_key()
        TESTS += SIGN_IN_TESTS
    else:
        print("skipped: the sign-in tests need openssl")
    for test in TESTS:
        test()
print("all provider tests passed")
