import { test } from "node:test";
import assert from "node:assert/strict";
import { createServer } from "node:http";
import { mkdirSync, mkdtempSync, writeFileSync, rmSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { Serane } from "serane-sdk";

const binary = process.env.SERANE_TEST_BINARY;
const warehouse = fileURLToPath(new URL("../examples/warehouse.mjs", import.meta.url));

// A streamed Chat Completions reply made of these choices.
function sse(...choices) {
  const events = choices.map(choice => JSON.stringify({ choices: [{ index: 0, ...choice }] }));
  return [...events, "[DONE]"].map(data => `data: ${data}\n\n`).join("");
}

function callingMcpTool(tool) {
  const args = JSON.stringify({ action: "call", tool, input: {} });
  const call = { index: 0, type: "function", id: "call_1", function: { name: "mcp", arguments: args } };
  return sse({ finish_reason: "tool_calls", delta: { role: "assistant", tool_calls: [call] } });
}

function saying(content) {
  return sse({ delta: { role: "assistant", content }, finish_reason: null }, { delta: {}, finish_reason: "stop" });
}

// A loopback Chat Completions server that keeps the body of each request and answers them from `replies`, the last
// one for any beyond it.
async function stubModel(t, replies) {
  const requests = [];
  const server = createServer(async (req, res) => {
    if (req.url.endsWith("/models")) return res.end('{"data":[{"id":"tiny"}]}');
    let body = "";
    for await (const chunk of req) body += chunk;
    requests.push(body);
    res.writeHead(200, { "Content-Type": "text/event-stream" });
    res.end(replies[Math.min(requests.length, replies.length) - 1]);
  });
  await new Promise(resolve => server.listen(0, "127.0.0.1", resolve));
  t.after(() => server.close());
  return { requests, url: "http://127.0.0.1:" + server.address().port };
}

// A home and project of its own, with the stub as the only provider. Returns what to connect with.
function workspace(t, baseUrl) {
  const home = mkdtempSync(join(tmpdir(), "serane-test-"));
  t.after(() => rmSync(home, { recursive: true, force: true }));
  const cwd = join(home, "workspace");
  mkdirSync(cwd);
  const config = join(cwd, "models.json");
  const stub = { api: "openai-completions", requiresKey: false, models: [{ id: "tiny" }], baseUrl };
  writeFileSync(config, JSON.stringify({ providers: { stub } }));
  return { cwd, env: { HOME: home, SHELL: "/bin/sh", SERANE_MODELS_FILE: config } };
}

test("native ACP with a loopback Chat Completions server", { skip: !binary, timeout: 20000 }, async t => {
  // The model's first reply calls the MCP tool; the next one answers.
  const { requests, url } = await stubModel(t, [callingMcpTool("mcp__warehouse__inventory"), saying("hi")]);
  const { cwd, env } = workspace(t, url);
  const client = await Serane.connect({ binary, provider: "stub", model: "tiny", env });
  try {
    const events = [];
    const mcpServers = [{ name: "warehouse", command: process.execPath, args: [warehouse] }];
    const session = await client.createSession({ cwd, onPermission: () => "allow", mcpServers });
    const reply = await session.prompt("Hello", { onEvent: event => events.push(event) });
    assert.ok(reply.text.endsWith("hi"), reply.text); // an undo-disk notice may precede it
    assert.ok(requests[1]?.includes("12 keyboards"), JSON.stringify(events));
  } finally {
    await client.close();
  }
});
