#!/usr/bin/env node
import { createInterface } from "node:readline";
import { isAbsolute } from "node:path";

let next = 0;
const running = new Map();
const send = message => process.stdout.write(JSON.stringify({ jsonrpc: "2.0", ...message }) + "\n");
for await (const line of createInterface({ input: process.stdin })) {
  const { method, id, params, result } = JSON.parse(line);
  const sessionId = params?.sessionId;
  const update = update => send({ method: "session/update", params: { sessionId, update } });
  const done = (sid, stopReason = "end_turn") => {
    send({ id: running.get(sid), result: { stopReason, usage: { totalTokens: 7 } } });
    running.delete(sid);
  };
  switch (method) {
    case "initialize":
      send({ id, result: { protocolVersion: 1 } });
      break;
    case "session/new":
      if (!isAbsolute(params.cwd)) process.exit(1);
      send({ id, result: { sessionId: ++next + "" } });
      break;
    case "session/prompt": {
      const text = params.prompt[0].text;
      if (text === "exit") process.exit(3);
      if (text === "malformed") {
        process.stdout.write("not JSON\n");
        break;
      }
      if (text === "error") {
        send({ id, error: { code: -32602, message: "bad prompt" } });
        break;
      }
      running.set(sessionId, id);
      if (text === "permission") {
        send({ method: "session/request_permission", id, params: {
          sessionId, toolCall: { title: "write" },
          options: [{ optionId: "allow" }, { optionId: "reject" }]
        } });
        break;
      }
      update({ sessionUpdate: "agent_message_chunk", content: {
        text: text === "args" ? process.argv.slice(2).join(" ") : text
      } });
      if (text === "wait") break;
      update({ sessionUpdate: "tool_call", toolCallId: "t", status: "pending" });
      update({ sessionUpdate: "tool_call_update", toolCallId: "t", status: "completed" });
      done(sessionId);
      break;
    }
    case "session/cancel": done(sessionId, "cancelled"); break;
    default: {
      const sid = [...running.keys()].find(key => running.get(key) === id);
      const { optionId } = result.outcome;
      if (optionId) send({ method: "session/update", params: { sessionId: sid,
        update: { sessionUpdate: "agent_message_chunk", content: { text: optionId } } } });
      done(sid, optionId ? "end_turn" : "cancelled");
    }
  }
}
