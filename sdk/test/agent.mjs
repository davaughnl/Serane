#!/usr/bin/env node
import { createInterface } from "node:readline";
import assert from "node:assert/strict";

assert.deepEqual(process.argv.slice(2), ["acp", "--approvals", "auto", "-s", "demo", "-m", "tiny"]);

const send = msg => console.log(JSON.stringify({ jsonrpc: "2.0", ...msg }));
const result = (id, value) => send({ id, result: value });
const update = (sessionId, data) => send({ method: "session/update", params: { sessionId, update: data } });
const say = (sessionId, text) =>
  update(sessionId, { sessionUpdate: "agent_message_chunk", content: { type: "text", text } });

let sessions = 0;
const prompts = new Map(); // session id -> the id of its prompt request

const handlers = {
  initialize(id) {
    // In two writes, so the client has to put a split line back together.
    process.stdout.write('{"jsonrpc":"2.0",');
    console.log(`"id":${id},"result":{"protocolVersion":1}}`);
  },
  "session/new"(id, { cwd, mcpServers }) {
    assert.ok(cwd.startsWith("/"));
    if (mcpServers.length) assert.equal(mcpServers[0].command, "warehouse");
    result(id, { sessionId: String(++sessions) });
  },
  "session/prompt"(id, { sessionId, prompt: [{ text }] }) {
    if (text === "exit") process.exit(1);
    if (text === "error") return send({ id, error: { code: -32000, message: "oops" } });
    prompts.set(sessionId, id);
    say(sessionId, text);
    if (text === "hang") return;
    const toolCall = { toolCallId: "t", kind: "edit", title: "Write", rawInput: {} };
    update(sessionId, { sessionUpdate: "tool_call", ...toolCall, status: "pending" });
    const options = [{ optionId: "allow" }, { optionId: "reject" }];
    send({ id: sessionId, method: "session/request_permission", params: { sessionId, toolCall, options } });
  },
  "session/cancel"(_, { sessionId }) {
    result(prompts.get(sessionId), { stopReason: "cancelled" });
  },
};

// The answer to a permission request, whose id is the session's.
function permitted(sessionId, { outcome }) {
  assert.equal(outcome.outcome, "selected");
  update(sessionId, { sessionUpdate: "tool_call_update", toolCallId: "t", status: "completed" });
  say(sessionId, outcome.optionId);
  result(prompts.get(sessionId), { stopReason: "end_turn" });
}

for await (const line of createInterface({ input: process.stdin })) {
  const { id, method, params, result: answer } = JSON.parse(line);
  if (Object.hasOwn(handlers, method)) handlers[method](id, params);
  else permitted(id, answer);
}
