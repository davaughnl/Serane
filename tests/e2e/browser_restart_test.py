"""Chrome going away mid-session must not leave the browser tool broken. A stand-in for Playwright; needs Node.js."""
import json, os, pathlib, shutil, subprocess, sys, tempfile

from terminal_test import check

if not shutil.which("node"):
    sys.exit(77)

# A page whose address contains "crash" takes Chrome down, as a crash or Cmd-Q would.
PLAYWRIGHT = """
let launches = 0;
function launch() {
  launches++;
  let alive = true, gone = () => {};
  const page = () => ({ on() {}, close: async () => {}, isClosed: () => !alive, url() { return this.at; },
    title: async () => 'launch ' + launches,
    async goto(url) { this.at = url; if (url.includes('crash')) { alive = false; gone(); } },
    evaluateHandle: async () => ({ getProperties: async () => new Map(), dispose: async () => {} }),
    evaluate: async () => '' });
  return { on(event, f) { if (event === 'disconnected') gone = f; }, close: async () => {},
    newContext: async () => ({ setDefaultTimeout() {}, setDefaultNavigationTimeout() {}, route: async () => {},
      newPage: async () => { if (!alive) throw Error('Target page, context or browser has been closed'); return page(); } }) };
}
export const chromium = { launch: async () => launch() };
"""

helper = pathlib.Path(__file__).resolve().parents[2] / "automation" / "browser.mjs"
with tempfile.TemporaryDirectory() as folder:
    module = pathlib.Path(folder, "playwright.mjs")
    module.write_text(PLAYWRIGHT)
    urls = ["http://a.test/", "http://a.test/crash", "http://a.test/"]
    lines = "".join(json.dumps({"jsonrpc": "2.0", "id": i, "method": "tools/call",
                                "params": {"name": "browser", "arguments": {"action": "open", "url": url}}}) + "\n"
                    for i, url in enumerate(urls))
    p = subprocess.run(["node", str(helper)], input=lines, capture_output=True, text=True, timeout=30,
                       env={**os.environ, "SERANE_PLAYWRIGHT": str(module)})
    answers = [json.loads(line)["result"] for line in p.stdout.splitlines()]
    check(not answers[0].get("isError"), "a page opens", p.stdout + p.stderr)
    check(not answers[2].get("isError") and "launch 2" in answers[2]["content"][0]["text"],
          "after Chrome goes away, the next open starts it again", p.stdout + p.stderr)
