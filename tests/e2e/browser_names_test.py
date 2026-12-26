"""A snapshot names a button made with <input>. A stand-in for Playwright; needs Node.js."""
import json, os, pathlib, shutil, subprocess, sys, tempfile

from terminal_test import check

if not shutil.which("node"):
    sys.exit(77)

# One page with <input type=submit value="Delete account"> and a filled text field.
PLAYWRIGHT = """
const input = (type, value) => ({ tagName: 'INPUT', type, value, getAttribute: () => null });
const found = [input('submit', 'Delete account'), input('text', 'typed secret')];
const handle = e => ({ evaluate: async f => f(e), dispose: async () => {} });
const page = { on() {}, close: async () => {}, isClosed: () => false, url: () => 'http://a.test/', title: async () => '',
  goto: async () => {}, evaluate: async () => '',
  evaluateHandle: async () => ({ getProperties: async () => new Map(found.map((e, i) => [i, handle(e)])), dispose: async () => {} }) };
export const chromium = { launch: async () => ({ on() {}, close: async () => {}, newContext: async () => ({
  setDefaultTimeout() {}, setDefaultNavigationTimeout() {}, route: async () => {}, newPage: async () => page }) }) };
"""

helper = pathlib.Path(__file__).resolve().parents[2] / "automation" / "browser.mjs"
with tempfile.TemporaryDirectory() as folder:
    module = pathlib.Path(folder, "playwright.mjs")
    module.write_text(PLAYWRIGHT)
    request = {"jsonrpc": "2.0", "id": 1, "method": "tools/call",
               "params": {"name": "browser", "arguments": {"action": "open", "url": "http://a.test/"}}}
    p = subprocess.run(["node", str(helper)], input=json.dumps(request) + "\n", capture_output=True, text=True, timeout=30,
                       env={**os.environ, "SERANE_PLAYWRIGHT": str(module)})
    rows = json.loads(json.loads(p.stdout)["result"]["content"][0]["text"])["elements"]
    check(rows == [[1, "submit", "Delete account"], [2, "text"]],
          "a button shows its caption, and a field doesn't show what is in it", p.stdout + p.stderr)
