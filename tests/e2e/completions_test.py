"""Provider configuration and Chat Completions through the real CLI and ACP loop. No live API keys."""
import contextlib
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from mock_http import serve

SERANE = os.path.abspath(sys.argv[1])
JSON = "application/json"


def check(condition, label, detail=""):
    if not condition:
        raise AssertionError(f"{label}\n{detail}")
    print("ok:", label, flush=True)


# Replies of the mock provider.

def server_sent(events):
    return "".join("data: " + json.dumps(event) + "\n\n" for event in events)


def delta(content, **extra):
    return {"choices": [{"index": 0, "delta": content, **extra}]}


def call_chunks(index, name, raw):
    """A tool call whose arguments arrive in two halves."""
    middle = max(1, len(raw) // 2)
    opening = {"index": index, "id": f"call_{index}", "type": "function",
               "function": {"name": name, "arguments": raw[:middle]}}
    rest = {"index": index, "function": {"arguments": raw[middle:]}}
    return [delta({"tool_calls": [part]}) for part in (opening, rest)]


def closing_chunks(step):
    """The finish reason, then the usage that trails it."""
    reason = step.get("finish", "tool_calls" if step.get("calls") else "stop")
    usage = {"choices": [], "usage": step.get("usage", {
        "prompt_tokens": 100, "completion_tokens": 8, "prompt_tokens_details": {"cached_tokens": 60}})}
    if "completion_time" in step:
        usage["time_info"] = {"completion_time": step["completion_time"]}
    return [delta({}, finish_reason=reason), usage]


def completion(step):
    """A Chat Completions stream for `step`: its text, or a dict of what to send. "cut" ends it early."""
    step = {"text": step} if isinstance(step, str) else step
    events = [delta({key: step[field]}) for field, key in (("reasoning", "reasoning_content"), ("text", "content"))
              if step.get(field)]
    for index, (name, args) in enumerate(step.get("calls", [])):
        events += call_chunks(index, name, step.get("raw", json.dumps(args)))
    cut = step.get("cut")
    if not cut:
        events += closing_chunks(step)
    done = "" if cut or step.get("no_done") else "data: [DONE]\n\n"
    return (server_sent(events) + done).encode()


# What the two other protocols answer, whatever the script says.
RESPONSES_DONE = [{"type": "response.completed", "response": {"output": [{
    "type": "message", "content": [{"type": "output_text", "text": "done"}]}]}}]
MESSAGES_DONE = [
    {"type": "message_start", "message": {}},
    {"type": "content_block_start", "index": 0, "content_block": {"type": "text", "text": ""}},
    {"type": "content_block_delta", "index": 0, "delta": {"type": "text_delta", "text": "done"}},
    {"type": "content_block_stop", "index": 0},
    {"type": "message_delta", "delta": {"stop_reason": "end_turn"}}, {"type": "message_stop"}]


class Provider(http.server.BaseHTTPRequestHandler):
    """Records each request on the server's `fixture` and answers it from the fixture's script."""

    def log_message(self, *args):
        pass

    def answer(self, status, body, content_type="text/event-stream"):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Retry-After", "0")
        self.end_headers()
        self.wfile.write(body)

    def record(self):
        self.fixture.paths.append(self.path)
        self.fixture.headers.append({k.lower(): v for k, v in self.headers.items()})

    def do_GET(self):
        self.record()
        self.answer(200, json.dumps({"data": [{"id": "coder"}, {"id": "other"}]}).encode(), JSON)

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.record()
        if body.get("tool_choice") == "none":
            self.fixture.summaries.append(body)
            return self.answer(200, completion("THE SUMMARY"))
        step = self.fixture.next_step(body)
        if isinstance(step, dict) and "http" in step:
            return self.answer(step["http"], json.dumps(step["body"]).encode(), JSON)
        for suffix, events in (("/responses", RESPONSES_DONE), ("/v1/messages", MESSAGES_DONE)):
            if self.path.endswith(suffix):
                return self.answer(200, server_sent(events).encode())
        self.answer(200, completion(step))


class Fixture:
    """A mock provider, and a home and workspace for serane to use it from."""

    def __init__(self, stack, script=("done",)):
        self.bodies, self.headers, self.summaries, self.paths = [], [], [], []
        self.script = script
        self.url = serve(stack, type("Handler", (Provider,), {"fixture": self}))
        self.home = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        self.workspace = self.home / "workspace"
        self.workspace.mkdir()
        self.config = self.home / ".serane/models.json"
        self.env = {"SERANE_APPROVALS": "ask", "PATH": os.environ["PATH"], "HOME": str(self.home),
                    "SERANE_USAGE_LOG": "off", "SERANE_CACHE_WARMING": "off"}

    def next_step(self, body):
        self.bodies.append(body)
        step = self.script[min(len(self.bodies), len(self.script)) - 1]
        return step(body) if callable(step) else step

    def use_keys(self, prefix, base):
        """A built-in provider's key, pointed at the mock."""
        self.env.update({prefix + "_API_KEY": "FAKE", prefix + "_BASE_URL": self.url + base})

    def configure(self, **changes):
        provider = {"api": "openai-completions", "baseUrl": self.url + "/v1", "requiresKey": False,
                    "models": [{"id": "coder", "contextWindow": 100000, "maxTokens": 4096}], **changes}
        self.write_config({"providers": {"fixture": provider}})

    def write_config(self, config):
        self.config.parent.mkdir(exist_ok=True)
        self.config.write_text(json.dumps(config))

    def run(self, *args, stdin="", prompt=True, provider="fixture", env=None):
        command = [SERANE, "--no-color", "--no-mcp", "--no-instructions", "--no-feedback", "--no-undo"]
        command += ["-s", provider] if provider else []
        command += list(args)
        command += ["hello"] if prompt and not stdin else []
        result = subprocess.run(command, cwd=self.workspace, env=env or self.env, input=stdin,
                                text=True, capture_output=True, timeout=45)
        return result.returncode, result.stdout + result.stderr


def configured(stack, script=("done",), **changes):
    f = Fixture(stack, script)
    f.configure(**changes)
    return f


def first_body(f):
    return f.bodies[0] if f.bodies else {}


def check_cerebras(stack):
    f = Fixture(stack, [{"calls": [["read_file", {"path": "a.txt"}]], "completion_time": 0.004},
                        {"text": "finished", "completion_time": 0.008}])
    f.use_keys("CEREBRAS", "/v1")
    (f.workspace / "a.txt").write_text("evidence")
    code, out = f.run(provider="cerebras")
    body = first_body(f)
    sampled = [body.get(key) for key in ("model", "temperature", "top_p")]
    check(code == 0 and len(f.bodies) == 2 and f.paths == ["/v1/chat/completions"] * 2 and
          sampled == ["inkling-2-small", 1, 1] and f.headers[0]["authorization"] == "Bearer FAKE" and
          "evidence" in json.dumps(f.bodies[1]["messages"]) and "1500.0 tok/s mean" in out,
          "Cerebras streams tool calls and reports mean server generation speed", out)


def check_shared_adapter(stack, provider, prefix, model, token_field):
    f = Fixture(stack)
    f.use_keys(prefix, "/v1/")
    code, out = f.run(provider=provider)
    body = first_body(f)
    check(code == 0 and f.paths == ["/v1/chat/completions"] and body.get("model") == model and
          f.headers[0].get("authorization") == "Bearer FAKE" and token_field in body,
          provider + " uses the shared Chat Completions adapter", out)
    others = ("include", "store", "prompt_cache_key", "output_config")
    check((body.get("reasoning_effort") == "high") == (provider == "groq") and not any(k in body for k in others),
          provider + " sends only supported request settings", str(body)[:200])


def lyber_run(stack, *args):
    f = Fixture(stack)
    f.use_keys("LYBER", "/v1")
    code, out = f.run(*args, provider="lyber")
    return f, code, out


def check_lyber(stack):
    f, code, out = lyber_run(stack, "-e", "medium")
    body = first_body(f)
    check(code == 0 and f.paths == ["/v1/chat/completions"] and body.get("model") == "deepseek-v4.1-flash-1214-abliterated" and
          f.headers[0].get("authorization") == "Bearer FAKE" and body.get("reasoning_effort") == "high" and
          body.get("stream_options") == {"include_usage": True} and "parallel_tool_calls" not in body,
          "Lyber uses Chat Completions, with medium effort sent as its high", out + json.dumps(body)[:300])
    f, code, out = lyber_run(stack, "-m", "ergo-abliterated")
    check(code == 0 and "reasoning_effort" not in f.bodies[0], "Ergo gets no effort, which it ignores", out)


def test_native_and_protocols(stack):
    check_cerebras(stack)
    check_shared_adapter(stack, "deepseek", "DEEPSEEK", "deepseek-flash", "max_tokens")
    check_shared_adapter(stack, "groq", "GROQ", "openai/gpt-oss-120b", "max_completion_tokens")
    check_lyber(stack)
    paths = {"openai-completions": "/chat/completions", "openai-responses": "/responses",
             "anthropic-messages": "/v1/messages"}
    for api, path in paths.items():
        f = Fixture(stack)
        f.configure(api=api, baseUrl=f.url, headers={"X-Client": "custom"})
        code, out = f.run()
        check(code == 0 and f.paths == [path] and f.headers[0]["x-client"] == "custom",
              "configured " + api + " routes through its own protocol", out)


def check_keys_are_withheld(f):
    """Neither configured secrets nor built-in providers' keys are in a tool's environment."""
    f.script = [{"calls": [["bash", {"command": "env"}]]}, "done"]
    f.bodies.clear()
    config = json.loads(f.config.read_text())
    config["providers"]["openai"] = {"apiKeyEnv": "REPLACEMENT_KEY"}
    f.write_config(config)
    f.env.update(OPENAI_API_KEY="fake-original-secret", REPLACEMENT_KEY="fake-replacement-secret")
    code, out = f.run("-y")
    content = json.dumps(f.bodies[1]["messages"])
    secrets = ("fake-custom-secret", "fake-gateway-secret", "fake-original-secret", "fake-replacement-secret")
    check(code == 0 and all(secret not in content for secret in secrets),
          "tools inherit neither custom credentials nor built-in provider keys", out)


def test_tools_and_keys(stack):
    reads = [["read_file", {"path": name}] for name in ("a.txt", "missing.txt")]
    f = configured(stack, [{"reasoning": "planning", "calls": reads}, "finished"], requiresKey=True,
                   apiKeyEnv="CUSTOM_TOKEN", headers={"X-Gateway-Key": "$GATEWAY_TOKEN"}, compat={"reasoningReplay": True})
    log = f.home / "usage.jsonl"
    f.env.update(CUSTOM_TOKEN="fake-custom-secret", GATEWAY_TOKEN="fake-gateway-secret", SERANE_USAGE_LOG=str(log))
    (f.workspace / "a.txt").write_text("FILE CONTENTS")
    code, out = f.run()
    messages = f.bodies[1]["messages"] if len(f.bodies) > 1 else []
    check(code == 0 and len(f.bodies) == 2 and f.bodies[0]["max_tokens"] == 4096 and
          messages[2]["reasoning_content"] == "planning" and len(messages[2]["tool_calls"]) == 2 and
          "FILE CONTENTS" in messages[3]["content"] and messages[4]["content"].startswith("[failed]"),
          "parallel streamed tool calls replay their ids, arguments, reasoning and results", out + str(messages))
    sent = ("Bearer fake-custom-secret", "fake-gateway-secret")
    check(all((h.get("authorization"), h.get("x-gateway-key")) == sent for h in f.headers),
          "configured authentication and extra headers reach the provider")
    usage = [json.loads(line) for line in log.read_text().splitlines()]
    check(len(usage) == 2 and all((u["input"], u["cache_read"], u["output"]) == (40, 60, 8) for u in usage),
          "trailing usage chunks are counted without charging cached input twice", str(usage))
    check_keys_are_withheld(f)


TOUCH_BLOCKED = [["bash", {"command": "touch blocked"}]]


def run_broken_call(stack, **flaw):
    f = configured(stack, [{"calls": TOUCH_BLOCKED, **flaw}, "recovered"])
    code, out = f.run("-y")
    return f, code, out


def check_broken_calls(stack):
    for flaw in ({"raw": '{"command":"touch blocked"'}, {"finish": "length"}):
        f, code, out = run_broken_call(stack, **flaw)
        check(code == 0 and len(f.bodies) == 2 and "Not run" in f.bodies[1]["messages"][-1]["content"] and
              not (f.workspace / "blocked").exists(), "malformed or truncated tool calls never execute", out)
    f, code, out = run_broken_call(stack, cut=True)
    check(code == 0 and len(f.bodies) == 2 and f.bodies[0] == f.bodies[1] and not (f.workspace / "blocked").exists(),
          "an unfinished stream is retried before any tool executes", out)


def check_approval(stack):
    f = configured(stack, [{"calls": [["write_file", {"path": "approved.txt", "content": "written"}]]}, "done"])
    target = f.workspace / "approved.txt"
    code, out = f.run()
    check(code != 0 and not target.exists(), "new providers use the existing approval flow", out)
    f.bodies.clear()
    code, out = f.run("-y")
    check(code == 0 and target.read_text() == "written", "approved writes complete through the new adapter", out)


def test_failures_and_approvals(stack):
    check_broken_calls(stack)
    check_approval(stack)
    limited = {"http": 429, "body": {"error": {"type": "rate_limit_error", "message": "slow down"}}}
    f = configured(stack, [limited, "done"])
    code, out = f.run()
    check(code == 0 and len(f.bodies) == 2, "Chat Completions uses the existing retry policy", out)


def check_config_errors(f):
    """Each is reported before anything is sent."""
    sent = len(f.paths)

    def refused(message, label):
        code, out = f.run()
        check(code == 1 and message in out and len(f.paths) == sent, label, out)

    f.env["SERANE_MODELS_FILE"] = str(f.home / "missing.json")
    refused("cannot read provider configuration", "missing explicit files fail before a request")
    del f.env["SERANE_MODELS_FILE"]
    f.configure(api="unsupported")
    refused("providers.fixture.api", "invalid config has an actionable error")
    f.configure(requiresKey=True, apiKeyEnv="MISSING_CUSTOM_KEY")
    refused("set MISSING_CUSTOM_KEY", "custom API keys are required when configured")


def check_local_endpoint(stack):
    f = configured(stack, compat={"streamUsage": False, "systemRole": "developer", "maxTokensField": "max_completion_tokens"})
    code, out = f.run()
    body = f.bodies[0]
    check(code == 0 and "stream_options" not in body and body["messages"][0]["role"] == "developer" and
          body["max_completion_tokens"] == 4096 and "authorization" not in f.headers[0],
          "local endpoints need no dummy API key and can override compatibility settings", out)
    code, out = f.run("models", prompt=False)
    check(code == 0 and "coder" in out and "other" in out and f.paths[-1] == "/v1/models", "custom providers support serane models", out)

    alternate = f.home / "alternate.json"
    f.config.replace(alternate)
    f.env["SERANE_MODELS_FILE"] = str(alternate)
    code, out = f.run()
    check(code == 0, "SERANE_MODELS_FILE selects an explicit configuration file", out)
    check_config_errors(f)


def check_messages_compat(stack):
    f = Fixture(stack)
    service = {"api": "anthropic-messages", "baseUrl": f.url, "models": [{"id": "kimi"}]}
    f.configure(**service)
    code, out = f.run()
    body, headers = f.bodies[0], f.headers[0]
    check(code == 0 and "fallbacks" not in body and "anthropic-beta" not in headers and "cache_control" in body,
          "other anthropic-messages services get no Anthropic-only betas", out + str(body)[:200])
    f.configure(**service, compat={"cacheControl": False, "thinking": False, "effort": False})
    code, out = f.run()
    body = f.bodies[-1]
    check(code == 0 and not {"cache_control", "thinking", "output_config"} & set(body),
          "anthropic-messages compat turns off caching, thinking and effort", out + str(body)[:200])


def test_configuration_and_models(stack):
    check_local_endpoint(stack)
    f = configured(stack, models=[{"id": "coder", "contextWindow": 32768}])
    code, out = f.run()
    check(code == 0 and f.bodies[0]["max_tokens"] == 8192,
          "without maxTokens, the output limit stays well inside a small context window", out + str(f.bodies[:1])[:200])
    check_messages_compat(stack)


TWO_MODELS = [{"id": "coder", "maxTokens": 4096}, {"id": "other", "maxTokens": 2048}]


def reasoning_in(body):
    return [m.get("reasoning_content") for m in body["messages"] if "reasoning_content" in m]


def check_resume(stack):
    f = configured(stack, [{"text": "first", "reasoning": "private planning"}, "second", "third"],
                   compat={"reasoningReplay": True}, models=TWO_MODELS)
    code, out = f.run()
    check(code == 0, "a Chat Completions session is saved", out)
    code, out = f.run("-c")
    check(code == 0 and "private planning" in reasoning_in(f.bodies[-1]),
          "resumed sessions restore reasoning and conversation history", out)
    code, out = f.run("-c", "-m", "other")
    check(code == 0 and f.bodies[-1]["max_tokens"] == 2048 and not reasoning_in(f.bodies[-1]),
          "model changes apply limits and leave out another model's reasoning", out)
    code, out = f.run("-c", stdin="/compact\nnext\n")
    check(code == 0 and len(f.summaries) == 1 and "THE SUMMARY" in json.dumps(f.bodies[-1]["messages"]) and
          "THE SUMMARY" not in out, "manual compaction summarizes and restores Chat Completions history", out)


def check_automatic_compaction(stack):
    read = [["read_file", {"path": "a.txt"}]]
    nearly_full = {"calls": read, "usage": {"prompt_tokens": 90000, "completion_tokens": 8}}
    script = [{"calls": read}, nearly_full, "done"]
    f = configured(stack, script)
    (f.workspace / "a.txt").write_text("test")
    code, out = f.run()
    check(code == 0 and len(f.summaries) == 1, "configured context limits trigger automatic compaction", out)

    later = {**f.env, "SERANE_COMPACT_AT": "95%"}
    f.bodies.clear()
    code, out = f.run(env=later)
    check(code == 0 and len(f.summaries) == 1 and len(f.bodies) == 3, "SERANE_COMPACT_AT moves where compaction starts", out)
    f.bodies.clear()
    code, out = f.run("--compact-at", "60000", env=later)
    check(code == 0 and len(f.summaries) == 2, "--compact-at takes a number of tokens and wins over the variable", out)
    code, out = f.run(env={**f.env, "SERANE_COMPACT_AT": "120"})
    check(code == 2 and "SERANE_COMPACT_AT" in out, "an invalid compaction setting is refused", out)


class Acp:
    """serane acp, spoken to one request at a time."""

    def __init__(self, f):
        self.proc = subprocess.Popen([SERANE, "-s", "fixture", "--no-undo", "acp"], cwd=f.workspace,
                                     env={**f.env, "SHELL": "/bin/sh"}, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True, bufsize=1)
        self.sent = 0

    def call(self, method, params):
        self.sent += 1
        request = {"jsonrpc": "2.0", "id": self.sent, "method": method, "params": params}
        self.proc.stdin.write(json.dumps(request) + "\n")
        self.proc.stdin.flush()
        for line in self.proc.stdout:
            message = json.loads(line)
            if message.get("id") == self.sent:
                return message
        raise AssertionError("ACP exited: " + self.proc.stderr.read())

    def close(self):
        self.proc.stdin.close()
        self.proc.wait(timeout=10)


def check_acp(stack):
    f = configured(stack, models=TWO_MODELS)
    # ACP imports a different provider file from the login shell after initial credential filtering.
    shell_config = f.home / "from-login-shell.json"
    f.config.replace(shell_config)
    (f.home / ".profile").write_text("export SERANE_MODELS_FILE='" + str(shell_config) + "'\n")
    with contextlib.closing(Acp(f)) as acp:
        acp.call("initialize", {"protocolVersion": 1})
        session = acp.call("session/new", {"cwd": str(f.workspace), "mcpServers": []})["result"]
        check([m["value"] for m in session["configOptions"][0]["options"]] == ["coder", "other"],
              "ACP exposes configured models")
        ident = session["sessionId"]
        acp.call("session/set_config_option", {"sessionId": ident, "configId": "model", "value": "other"})
        reply = acp.call("session/prompt", {"sessionId": ident, "prompt": [{"type": "text", "text": "hi"}]})
        check("result" in reply and f.bodies[0]["model"] == "other" and f.bodies[0]["max_tokens"] == 2048,
              "ACP model selection uses the shared adapter and configured limits", str(reply))


def test_resume_compaction_and_acp(stack):
    check_resume(stack)
    check_automatic_compaction(stack)
    check_acp(stack)


with contextlib.ExitStack() as stack:
    for test in (test_native_and_protocols, test_tools_and_keys, test_failures_and_approvals,
                 test_configuration_and_models, test_resume_compaction_and_acp):
        test(stack)
print("all Chat Completions tests passed")
