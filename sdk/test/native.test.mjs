import { test } from "node:test";
import assert from "node:assert/strict";
import { createServer } from "node:http";
import { mkdirSync, mkdtempSync, writeFileSync, rmSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { Serane } from "serane-sdk";

const binary = process.env.SERANE_TEST_BINARY;

const sse = (...choices) =>
  choices.map(choice => `data: ${JSON.stringify({ choices: [{ index: 0, ...choice }] })}\n\n`).join("") + "data: [DONE]\n\n";

// The model's first reply calls the MCP tool; the next one answers.
const toolCall = sse({ finish_reason: "tool_calls", delta: { role: "assistant", tool_calls: [{
  index: 0, type: "function", id: "call_1",
  function: { name: "mcp", arguments: JSON.stringify({ action: "call", tool: "mcp__warehouse__inventory", input: {} }) }
}] } });
const answer = sse({ delta: { role: "assistant", content: "hi" }, finish_reason: null }, { delta: {}, finish_reason: "stop" });

// A loopback Chat Completions server that keeps the body of each request.
async function stubModel(t) {
  const requests = [];
  const server = createServer(async (req, res) => {
    if (req.url.endsWith("/models")) return res.end('{"data":[{"id":"tiny"}]}');
    let body = "";
    for await (const chunk of req) body += chunk;
    requests.push(body);
    res.writeHead(200, { "Content-Type": "text/event-stream" });
    res.end(requests.length === 1 ? toolCall : answer);
  });
  await new Promise(resolve => server.listen(0, "127.0.0.1", resolve));
  t.after(() => server.close());
  return { requests, url: "http://127.0.0.1:" + server.address().port };
}

test("native ACP with a loopback Chat Completions server", { skip: !binary, timeout: 20000 }, async t => {
  const home = mkdtempSync(join(tmpdir(), "serane-test-"));
  const cwd = join(home, "workspace");
  mkdirSync(cwd);
  t.after(() => rmSync(home, { recursive: true, force: true }));
  const { requests, url } = await stubModel(t);
  const config = join(cwd, "models.json");
  writeFileSync(config, JSON.stringify({ providers: { stub: {
    api: "openai-completions", requiresKey: false, models: [{ id: "tiny" }], baseUrl: url
  } } }));
  const client = await Serane.connect({ binary, provider: "stub", model: "tiny",
    env: { HOME: home, SHELL: "/bin/sh", SERANE_MODELS_FILE: config } });
  try {
    const events = [];
    const s = await client.createSession({
      cwd, onPermission: () => "allow",
      mcpServers: [{ name: "warehouse", command: process.execPath,
        args: [fileURLToPath(new URL("../examples/warehouse.mjs", import.meta.url))] }]
    });
    const reply = await s.prompt("Hello", { onEvent: event => events.push(event) });
    assert.ok(reply.text.endsWith("hi"), reply.text); // an undo-disk notice may precede it
    assert.ok(requests[1]?.includes("12 keyboards"), JSON.stringify(events));
  } finally {
    await client.close();
  }
});
