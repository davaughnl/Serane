// A minimal stdio MCP server with one tool. Only protocol messages may go to stdout.
import { createInterface } from "node:readline";

const inventory = {
  name: "inventory", description: "Read warehouse stock",
  inputSchema: { type: "object", properties: {}, additionalProperties: false }
};

for await (const line of createInterface({ input: process.stdin })) {
  const { id, method, params } = JSON.parse(line);
  if (id == null) continue; // notification
  let result;
  if (method === "initialize") {
    result = { protocolVersion: "2025-11-25", capabilities: { tools: {} },
      serverInfo: { name: "warehouse", version: "1" } };
  } else if (method === "tools/list") {
    result = { tools: [inventory] };
  } else if (method === "tools/call" && params.name === inventory.name) {
    result = { content: [{ type: "text", text: "12 keyboards in stock" }] };
  }
  const answer = result ? { result } : { error: { code: -32601, message: "Unknown method or tool" } };
  console.log(JSON.stringify({ jsonrpc: "2.0", id, ...answer }));
}
