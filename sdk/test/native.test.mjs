import { test } from "node:test";
import assert from "node:assert/strict";
import { createServer } from "node:http";
import { mkdirSync, mkdtempSync, writeFileSync, rmSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { Pikachu } from "@govijr/pikachu-sdk";

const binary = process.env.PIKACHU_TEST_BINARY;
test("native ACP with a loopback Chat Completions server", { skip: !binary, timeout: 20000 }, async t => {
  const home = mkdtempSync(join(tmpdir(), "pikachu-test-"));
  const cwd = join(home, "workspace");
  mkdirSync(cwd);
  t.after(() => rmSync(home, { recursive: true, force: true }));
  const requests = [];
  const server = createServer(async (req, res) => {
    if (req.url.endsWith("/models")) return res.end('{"data":[{"id":"tiny"}]}');
    let body = "";
    for await (const chunk of req) body += chunk;
    requests.push(body);
    if (requests.length === 3) {
      res.writeHead(400, { "Content-Type": "application/json" });
      return res.end(JSON.stringify({ error: { message: "mock rejection" } }));
    }
    res.writeHead(200, { "Content-Type": "text/event-stream" });
    if (requests.length === 1) {
      const args = { action: "call", tool: "mcp__warehouse__inventory", input: {} };
      const call = { index: 0, type: "function", id: "call_1",
        function: { name: "mcp", arguments: JSON.stringify(args) } };
      const delta = { role: "assistant", tool_calls: [call] };
      const data = { choices: [{ index: 0, delta, finish_reason: "tool_calls" }] };
      return res.end("data: " + JSON.stringify(data) + "\n\ndata: [DONE]\n\n");
    }
    res.write('data: {"choices":[{"index":0,"delta":{"role":"assistant","content":"hi"},"finish_reason":null}]}\n\n');
    res.end('data: {"choices":[{"index":0,"delta":{},"finish_reason":"stop"}]}\n\ndata: [DONE]\n\n');
  });
  await new Promise(resolve => server.listen(0, "127.0.0.1", resolve));
  t.after(() => server.close());
  const config = join(cwd, "models.json");
  writeFileSync(config, JSON.stringify({ providers: { stub: {
    api: "openai-completions", requiresKey: false, models: [{ id: "tiny" }],
    baseUrl: "http://127.0.0.1:" + server.address().port
  } } }));
  const client = await Pikachu.connect({ binary, provider: "stub", model: "tiny",
    env: { HOME: home, SHELL: "/bin/sh", PIKACHU_MODELS_FILE: config } });
  try {
    const events = [];
    const s = await client.createSession({
      cwd, onPermission: () => "allow",
      mcpServers: [{ name: "warehouse", command: process.execPath,
        args: [fileURLToPath(new URL("../examples/warehouse.mjs", import.meta.url))] }]
    });
    const reply = await s.prompt("Hello", { onEvent: event => events.push(event) });
    assert.equal(reply.text, "hi");
    await assert.rejects(s.prompt("Fail"), { code: -32000, message: /Generation failed/ });
    assert.equal((await s.prompt("Recover")).stopReason, "end_turn");
    assert.ok(requests[1]?.includes("12 keyboards"), JSON.stringify(events));
  } finally {
    await client.close();
  }
});
