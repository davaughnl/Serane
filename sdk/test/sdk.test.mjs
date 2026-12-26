import { test } from "node:test";
import assert from "node:assert/strict";
import { fileURLToPath } from "node:url";
import { Serane, RpcError } from "serane-sdk";

async function connect(t) {
  const client = await Serane.connect({
    binary: fileURLToPath(new URL("./agent.mjs", import.meta.url)), provider: "demo", model: "tiny"
  });
  t.after(() => client.close());
  return client;
}

test("routes concurrent sessions and fails closed", async t => {
  const client = await connect(t);
  const sessions = await Promise.all([
    async () => "allow", undefined, () => "always", () => { throw Error(); }
  ].map(onPermission => client.createSession({ onPermission, mcpServers: [{ name: "app", command: "warehouse" }] })));
  const events = [];
  const replies = await Promise.all(sessions.map((s, i) =>
    s.prompt(String(i), { onEvent: e => { if (!i) events.push(e); } })));
  assert.deepEqual(replies.map(r => r.text), ["0allow", "1reject", "2reject", "3reject"]);
  assert.deepEqual(events.map(e => e.status ?? e.type), ["text", "pending", "completed", "text"]);
});

test("busy, cancel, reuse, RPC errors and shutdown", async t => {
  const client = await connect(t);
  const s = await client.createSession();
  const ac = new AbortController();
  const active = s.prompt("hang", { signal: ac.signal });
  await assert.rejects(s.prompt("busy"), /already/);
  ac.abort();
  assert.equal((await active).stopReason, "cancelled");
  await assert.rejects(s.prompt("error"), RpcError);
  assert.equal((await s.prompt("ok")).text, "okreject");
  const pending = assert.rejects(s.prompt("hang"), /closed/);
  await Promise.all([client.close(), client.close(), pending]);
  await assert.rejects(s.prompt("late"), /closed/);
});

test("spawn failure and unexpected EOF", async t => {
  await assert.rejects(Serane.connect({ binary: "/missing/serane" }), /ENOENT/);
  const client = await connect(t);
  const s = await client.createSession();
  await assert.rejects(s.prompt("exit"), /disconnected/);
});

test("null options mean the defaults, for callers without types", async t => {
  const client = await Serane.connect({
    binary: fileURLToPath(new URL("./agent.mjs", import.meta.url)), provider: "demo", model: "tiny", approvals: null
  });
  t.after(() => client.close());
  const s = await client.createSession({ cwd: null, mcpServers: null });
  assert.equal((await s.prompt("ok")).text, "okreject");
});
