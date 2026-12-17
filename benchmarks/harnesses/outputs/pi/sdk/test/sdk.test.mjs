import { test } from "node:test";
import assert from "node:assert/strict";
import { execFile, execFileSync } from "node:child_process";
import { promisify } from "node:util";
import { fileURLToPath } from "node:url";
import { createAgent, RpcError } from "libpikachu";

async function setup(t) {
  const agent = await createAgent({
    executable: fileURLToPath(new URL("./peer.mjs", import.meta.url)),
    provider: "example", model: "test"
  });
  t.after(() => agent.close());
  return agent;
}

test("configuration, concurrent sessions and ordered events", async t => {
  const agent = await setup(t);
  const a = await agent.session(), b = await agent.session();
  const [one, two] = await Promise.all([a.prompt("args"), b.prompt("⚡")]);
  assert.equal(one.text, "acp --approvals ask -p example -m test");
  assert.equal(two.text, "⚡");
  const types = [];
  for await (const event of a.stream("go")) types.push(event.type);
  assert.deepEqual(types, ["text", "tool_call", "tool_update", "done"]);
  await assert.rejects(a.prompt("error"), RpcError);
  assert.equal((await a.prompt("again")).usage.totalTokens, 7);
});

test("permission decisions are scoped and fail closed", async t => {
  const agent = await setup(t);
  for (const [onPermission, expected] of [
    [undefined, "reject"], [() => { throw Error(); }, "reject"],
    [() => "always", "reject"], [async () => "allow", "allow"]
  ]) {
    const s = await agent.session({ onPermission });
    assert.equal((await s.prompt("permission")).text, expected);
  }
  const s = await agent.session({ onPermission: () => "cancel" });
  assert.equal((await s.prompt("permission")).stopReason, "cancelled");
});

test("busy turns, cancellation, early break and shutdown", async t => {
  const agent = await setup(t);
  const s = await agent.session();
  const waiting = s.prompt("wait");
  await assert.rejects(s.prompt("busy"), /already/);
  s.cancel();
  assert.equal((await waiting).stopReason, "cancelled");
  for await (const event of s.stream("wait")) break;
  const rejection = assert.rejects(s.prompt("wait"), /closed/);
  await Promise.all([agent.close(), agent.close(), rejection]);
  await assert.rejects(agent.session(), /closed/);
});

test("spawn and exit failures reject callers", async t => {
  await assert.rejects(createAgent({ executable: "/missing/pikachu" }), /ENOENT/);
  const agent = await setup(t);
  const s = await agent.session();
  await assert.rejects(s.prompt("exit"), /closed stdout|exited/);
});

test("protocol failure rejects every active session", async t => {
  const agent = await setup(t);
  const a = await agent.session(), b = await agent.session();
  await Promise.all([
    assert.rejects(a.prompt("wait"), /Invalid ACP/),
    assert.rejects(b.prompt("malformed"), /Invalid ACP/)
  ]);
});

test("application tools advertise schemas, execute and report invalid input", () => {
  const input = [
    ["initialize", { protocolVersion: "2024-11-05" }],
    ["tools/list", {}],
    ["tools/call", { name: "lookup", arguments: { sku: "A42" } }],
    ["tools/call", { name: "lookup", arguments: {} }],
    ["tools/call", { name: "toString" }]
  ].map(([method, params], id) => JSON.stringify({ jsonrpc: "2.0", id, method, params })).join("\n");
  const output = execFileSync(process.execPath, ["examples/tools.mjs"], { input, encoding: "utf8" });
  const [init, list, price, invalid, unknown] = output.trim().split("\n").map(line => JSON.parse(line).result);
  assert.deepEqual(init.capabilities.tools, {});
  assert.deepEqual(list.tools[0].inputSchema.required, ["sku"]);
  assert.equal(price.content[0].text, "$19.95");
  assert.equal(invalid.isError, true);
  assert.equal(unknown.isError, true);
});

test("real ACP and MCP via loopback", { skip: !process.env.PIKACHU_BIN }, async () => {
  const { stdout } = await promisify(execFile)(process.execPath, ["examples/offline.mjs"], { timeout: 20000 });
  assert.match(stdout, /Permission: store: lookup/);
  assert.match(stdout, /A42 costs \$19\.95/);
  assert.match(stdout, /status: 'completed'/);
});
