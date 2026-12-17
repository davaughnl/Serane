import { createInterface } from "node:readline";

export interface Tool {
  description: string;
  inputSchema: { type: "object"; [key: string]: unknown };
  run(input: Record<string, unknown>): string | Promise<string>;
}

/** Run in a dedicated MCP subprocess. Reserve stdout for the protocol. */
export async function serveTools(tools: Record<string, Tool>) {
  const list = Object.entries(tools).map(([name, { description, inputSchema }]) =>
    ({ name, description, inputSchema }));
  for await (const line of createInterface({ input: process.stdin })) {
    const { id, method, params } = JSON.parse(line);
    if (id == null) continue;
    const reply = (body: object) =>
      process.stdout.write(JSON.stringify({ jsonrpc: "2.0", id, ...body }) + "\n");
    switch (method) {
      case "initialize":
        reply({ result: {
          protocolVersion: params.protocolVersion, capabilities: { tools: {} },
          serverInfo: { name: "libpikachu", version: "0.1.0" }
        } });
        break;
      case "ping": reply({ result: {} }); break;
      case "tools/list": reply({ result: { tools: list } }); break;
      case "tools/call": {
        try {
          if (!Object.hasOwn(tools, params.name)) throw new Error("Unknown tool");
          const text = await tools[params.name].run(params.arguments ?? {});
          reply({ result: { content: [{ type: "text", text }] } });
        } catch (error) {
          const text = error instanceof Error ? error.message : "Tool failed";
          reply({ result: { isError: true, content: [{ type: "text", text }] } });
        }
        break;
      }
      default: reply({ error: { code: -32601, message: "Method not found" } });
    }
  }
}
