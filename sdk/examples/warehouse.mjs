// A minimal stdio MCP server with one tool. Only protocol messages may go to stdout.
import { createInterface } from "node:readline";

const inventory = {
  name: "inventory", description: "Read warehouse stock",
  inputSchema: { type: "object", properties: {}, additionalProperties: false }
};

// The result of each request the server knows. Nothing for any other method or tool.
const handlers = {
  initialize: () => ({ protocolVersion: "2025-11-25", capabilities: { tools: {} },
    serverInfo: { name: "warehouse", version: "1" } }),
  "tools/list": () => ({ tools: [inventory] }),
  "tools/call": (params) => params.name === inventory.name
    ? { content: [{ type: "text", text: "12 keyboards in stock" }] }
    : undefined
};

function reply(id, result) {
  const answer = result ? { result } : { error: { code: -32601, message: "Unknown method or tool" } };
  console.log(JSON.stringify({ jsonrpc: "2.0", id, ...answer }));
}

for await (const line of createInterface({ input: process.stdin })) {
  const { id, method, params } = JSON.parse(line);
  if (id == null) continue; // notification
  reply(id, Object.hasOwn(handlers, method) ? handlers[method](params) : undefined);
}
