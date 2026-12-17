// Minimal stdio MCP server. Only protocol messages belong on stdout.
import { createInterface } from "node:readline";

const inventory = {
  name: "inventory", description: "Read warehouse stock",
  inputSchema: { type: "object", properties: {}, additionalProperties: false }
};

for await (const line of createInterface({ input: process.stdin })) {
  const { id, method, params } = JSON.parse(line);
  if (id == null) continue;
  const reply = { jsonrpc: "2.0", id };
  if (method === "initialize") {
    reply.result = {
      protocolVersion: "2025-11-25", capabilities: { tools: {} },
      serverInfo: { name: "warehouse", version: "1" }
    };
  } else if (method === "tools/list") {
    reply.result = { tools: [inventory] };
  } else if (method === "tools/call" && params.name === inventory.name) {
    reply.result = { content: [{ type: "text", text: "12 keyboards in stock" }] };
  } else {
    reply.error = { code: -32601, message: "Unknown method or tool" };
  }
  console.log(JSON.stringify(reply));
}
