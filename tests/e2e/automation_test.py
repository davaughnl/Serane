"""Opt-in integration tests. Uses a mock model, loopback web page and an optional disposable macOS app."""
from contextlib import ExitStack
from pathlib import Path
import http.server
import json
import os
import subprocess
import sys
import tempfile
import cli_test as fixture
from mock_http import serve


class Page(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.end_headers()
        self.wfile.write(b"""<title>Fixture</title><label>City<input id=city></label>
        <button onclick="document.querySelector('p').innerText='Hello '+city.value">Greet</button>
        <p>Ready</p><input type=password value=privateFixture>
        <select><option>Blue</option><option>Green</option></select><script>console.warn('test-warning')</script>""")


def run(script, *flags, allow=True, env=None):
    errors = []
    def guarded(step):
        def callback(body):
            try:
                return step(body)
            except Exception as error:
                errors.append(error)
                return "stop"
        return callback
    api = fixture.Api([guarded(step) if callable(step) else step for step in script])
    command = [fixture.AX, "--no-undo", "--no-mcp", "--no-save", "--no-instructions", "--no-feedback"]
    proc = subprocess.run(command + (["-y"] if allow else []) + list(flags) + ["test automation"],
                          cwd=fixture.work, env={**api.env, **(env or {})}, stdin=subprocess.DEVNULL,
                          text=True, capture_output=True, timeout=65)
    if errors:
        raise errors[0]
    if (proc.returncode == 0) != allow:
        raise AssertionError(proc.stdout + proc.stderr)
    return api


def result(body):
    return body["messages"][-1]["content"][-1]


def unpack(body):
    block = result(body)
    assert not block.get("is_error"), str(block)[:800]
    return json.loads(block["content"][0]["text"])


def browser(origin):
    state = {}
    def call(action, **args):
        return [["browser", dict(state, action=action, **args)]]

    def opened(body):
        page = unpack(body)
        assert page["title"] == "Fixture" and "privateFixture" not in str(page)
        assert page["elements"][0][2] == "City"
        assert page["elements"][1][2] == "Greet"
        state.update({k: page[k] for k in ("origin", "tab", "revision")})
        return call("inspect",ref=1)

    def inspect(body):
        assert unpack(body)["width"] > 0
        return call("fill", ref=1, text="Oslo")

    def replay(body):
        assert "changed" in unpack(body)
        return call("click", ref=2)

    def stale(body):
        assert result(body)["is_error"] and "Stale" in str(result(body))
        return call("snapshot")

    def click(body):
        state["revision"] = unpack(body)["revision"]
        return call("click", ref=2)

    def clicked(body):
        assert "Hello Oslo" in unpack(body)["text"]
        return call("wait", text="Hello Oslo")

    def shot(body):
        state["revision"] = unpack(body)["revision"]
        return call("screenshot", ref=2)

    def image(body):
        assert result(body)["content"][1]["source"]["media_type"] == "image/jpeg"
        return call("debug")

    def debug(body):
        assert "test-warning" in unpack(body)["errors"]
        return call("snapshot", origin="https://wrong.example")

    def wrong(body):
        assert result(body)["is_error"] and "origin" in str(result(body))
        return call("close")

    api = run([call("open",url=origin),opened,inspect,replay,stale,click,clicked,shot,image,debug,wrong,"done"],"--browser",
              env={"PIKACHU_BROWSER_ORIGINS":origin})
    assert unpack(api.bodies[-1]) == {"closed":1}
    print("passed isolated Chrome, semantic refs, stale guard, origin check, screenshot and console")


def desktop(bundle):
    state = {"app": bundle}
    def call(action, **args):
        return [["computer",dict(state,action=action,**args)]]

    def fill(body):
        page = unpack(body)
        state["revision"] = page["revision"]
        ref = next(r[0] for r in page["elements"] if r[1] == "AXTextField")
        return call("fill",ref=ref,text="Oslo")

    def filled(body):
        assert unpack(body)["dispatched"] == "fill"
        return call("snapshot")

    def snapshot(body):
        page = unpack(body)
        assert page["app"] == bundle
        state["revision"] = page["revision"]
        return call("screenshot")

    def click(body):
        unpack(body)
        assert result(body)["content"][1]["type"] == "image", str(result(body))[:300]
        first = unpack(api_body[0])
        ref = next(r[0] for r in first["elements"] if r[1:3] == ["AXButton","Run test"])
        return call("click",ref=ref)

    api_body = []
    def start(body):
        api_body.append(body)
        return snapshot(body)

    def verify(body):
        assert unpack(body)["dispatched"] == "click"
        return call("snapshot")

    api = run([call("snapshot"),fill,filled,start,click,verify,"done"],"--computer-use",
              env={"PIKACHU_COMPUTER_APPS":bundle})
    assert "Clicked Oslo" in str(unpack(api.bodies[-1]))
    print("passed scoped macOS window snapshot, screenshot, AXValue and AXPress")


with tempfile.TemporaryDirectory(prefix="pikachu_automation_") as folder, ExitStack() as servers:
    fixture.work = os.path.realpath(folder)
    fixture.servers = servers
    disabled = run([[["browser", {"action":"tabs"}],["computer", {"action":"status"}]],"done"])
    assert all(r["is_error"] for r in disabled.results())
    assert not {"browser","computer"}.intersection(t["name"] for t in disabled.bodies[0]["tools"])
    if "--browser" in sys.argv:
        denied = run([[["browser", {"action":"tabs"}]]],"--browser",allow=False)
        assert len(denied.bodies) == 1
        bad = run([[["browser",{"action":"open","url":"file:///"}]],"done"],"--browser")
        assert bad.results()[0]["is_error"]
        denied_origin = run([[["browser",{"action":"open","url":"http://127.0.0.1:1"}]],"done"],"--browser",
                            env={"PIKACHU_BROWSER_ORIGINS":"https://example.invalid"})
        assert "outside PIKACHU_BROWSER_ORIGINS" in str(denied_origin.results())
        browser(serve(servers,Page))
    if "--computer" in sys.argv:
        status = run([[["computer",{"action":"status"}]],"done"],"--computer-use")
        print("macOS permissions",unpack(status.bodies[-1]))
        denied_app = run([[["computer",{"action":"snapshot","app":"invalid.example"}]],"done"],"--computer-use",
                         env={"PIKACHU_COMPUTER_APPS":"local.pikachu.AutomationFixture"})
        assert "outside PIKACHU_COMPUTER_APPS" in str(denied_app.results())
    if "--fixture" in sys.argv:
        desktop("local.pikachu.AutomationFixture")
