import { createInterface } from 'node:readline'

export interface Tool {
  description: string
  inputSchema: { type: 'object', [key: string]: unknown }
  run(input: Record<string, unknown>): string | Promise<string>
}

// Small stdio MCP server for application-owned tools. Reserve stdout for RPC.
export async function serveTools(tools: Record<string, Tool>): Promise<void> {
  for await (const line of createInterface({ input: process.stdin })) {
    const { id, method, params } = JSON.parse(line)
    if (id == null) continue
    const reply = (body: object) => process.stdout.write(JSON.stringify({ jsonrpc: '2.0', id, ...body }) + '\n')
    if (method === 'initialize') {
      reply({ result: { protocolVersion: params.protocolVersion, capabilities: { tools: {} },
        serverInfo: { name: 'libpikachu', version: '0.1.0' } } })
    } else if (method === 'tools/list') {
      reply({ result: { tools: Object.entries(tools).map(([name, { description, inputSchema }]) =>
        ({ name, description, inputSchema })) } })
    } else if (method === 'tools/call' && Object.hasOwn(tools, params.name)) {
      try {
        const text = await tools[params.name].run(params.arguments ?? {})
        reply({ result: { content: [{ type: 'text', text }] } })
      } catch {
        reply({ result: { isError: true, content: [{ type: 'text', text: 'Tool execution failed' }] } })
      }
    } else reply({ error: { code: -32601, message: 'Unknown method or tool' } })
  }
}
