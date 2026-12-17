import { createServer } from 'node:http'
import { randomBytes } from 'node:crypto'
import { once } from 'node:events'
import type { Tool } from './types.js'

// Only the subset of Streamable HTTP used by Pikachu's MCP client.
export async function serveTools(tools: Record<string, Tool>) {
  const catalog = new Map(Object.entries(tools))
  const definitions = Array.from(catalog, ([name, tool]) => {
    if (!/^[a-zA-Z0-9_-]{1,48}$/.test(name) || typeof tool.execute !== 'function'
        || tool.inputSchema?.type !== 'object') throw new TypeError(`Invalid tool: ${name}`)
    return { name, description: tool.description, inputSchema: tool.inputSchema }
  })
  const token = `Bearer ${randomBytes(32).toString('hex')}`
  const server = createServer(async (req, res) => {
    if (req.method !== 'POST' || req.headers.authorization !== token || req.headers.origin) {
      res.writeHead(403).end()
      return
    }
    const abort = new AbortController()
    res.once('close', () => abort.abort())
    try {
      let body = ''
      for await (const part of req.setEncoding('utf8')) {
        body += part
        if (body.length > 1024 * 1024) return void res.writeHead(413).end()
      }
      const { id, method, params } = JSON.parse(body)
      if (id === undefined) return void res.writeHead(202).end()
      const reply = (payload: object) => {
        res.setHeader('Content-Type', 'application/json')
        res.end(JSON.stringify({ jsonrpc: '2.0', id, ...payload }))
      }
      if (method === 'initialize') {
        reply({ result: { protocolVersion: params.protocolVersion, capabilities: { tools: {} },
          serverInfo: { name: 'app', version: '1' } } })
      } else if (method === 'tools/list') {
        reply({ result: { tools: definitions } })
      } else if (method === 'tools/call') {
        const tool = catalog.get(params.name)
        const input = params.arguments ?? {}
        if (!tool || typeof input !== 'object' || Array.isArray(input)) {
          return reply({ error: { code: -32602, message: 'Invalid tool or input' } })
        }
        try {
          const text = await tool.execute(input, abort.signal)
          if (typeof text !== 'string') throw new TypeError()
          reply({ result: { content: [{ type: 'text', text }] } })
        } catch {
          reply({ result: { isError: true, content: [{ type: 'text', text: 'Application tool failed' }] } })
        }
      } else {
        reply({ error: { code: -32601, message: 'Method not found' } })
      }
    } catch {
      res.writeHead(400).end()
    }
  })
  server.listen(0, '127.0.0.1')
  await once(server, 'listening')
  const address = server.address()
  if (!address || typeof address === 'string') throw new Error('No tool server address')
  return {
    config: { name: 'app', type: 'http', url: `http://127.0.0.1:${address.port}/mcp`,
      headers: [{ name: 'Authorization', value: token }] },
    close() {
      server.close()
      server.closeAllConnections()
    }
  }
}
