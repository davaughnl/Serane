#!/usr/bin/env node
import { createInterface } from "node:readline";
import assert from "node:assert/strict";

assert.deepEqual(process.argv.slice(2), ["acp", "--approvals", "ask", "-p", "demo", "-m", "tiny"]);
let count = 0;
const running = new Map();
const send = msg => console.log(JSON.stringify({ jsonrpc: "2.0", ...msg }));
const result = (id, value) => send({ id, result: value });
const update = (sessionId, data) => send({ method: "session/update", params: { sessionId, update: data } });
for await (const line of createInterface({ input: process.stdin })) {
  const { id, method, params, result: answer } = JSON.parse(line);
  if (method === "initialize") {
    process.stdout.write('{"jsonrpc":"2.0",');
    console.log('"id":' + id + ',"result":{"protocolVersion":1}}');
  } else if (method === "session/new") {
    assert.ok(params.cwd.startsWith("/"));
    if (params.mcpServers.length) assert.equal(params.mcpServers[0].command, "warehouse");
    result(id, { sessionId: String(++count) });
  } else if (method === "session/prompt") {
    const { sessionId, prompt: [{ text }] } = params;
    if (text === "missing") { send({ id }); continue; }
    if (text === "both") { send({ id, result: null, error: { code: -32000, message: "oops" } }); continue; }
    if (text === "bad error") { send({ id, error: null }); continue; }
    if (text === "exit") process.exit(1);
    if (text === "error") {
      send({ id, error: { code: -32000, message: "oops" } });
      continue;
    }
    running.set(sessionId, id);
    update(sessionId, { sessionUpdate: "agent_message_chunk", content: { type: "text", text } });
    if (text === "hang") continue;
    const toolCall = { toolCallId: "t", kind: "edit", title: "Write", rawInput: {} };
    update(sessionId, { sessionUpdate: "tool_call", ...toolCall, status: "pending" });
    send({ id: sessionId, method: "session/request_permission", params: {
      sessionId, toolCall, options: [{ optionId: "allow" }, { optionId: "reject" }]
    } });
  } else if (method === "session/cancel") {
    result(running.get(params.sessionId), { stopReason: "cancelled" });
  } else {
    assert.equal(answer.outcome.outcome, "selected");
    update(id, { sessionUpdate: "tool_call_update", toolCallId: "t", status: "completed" });
    update(id, { sessionUpdate: "agent_message_chunk", content: { type: "text", text: answer.outcome.optionId } });
    result(running.get(id), { stopReason: "end_turn" });
  }
}
